#include "ufs.h"
#include "blk.h"
#include "pci/pci.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "time/timer.h"
#include "sync/mutex.h"
#include "console/kprintf.h"
#include "lib/string.h"

/* UFSHCI Registers (MMIO offsets) */
#define UFS_REG_CAP         0x00
#define UFS_REG_VER         0x08
#define UFS_REG_AHIT        0x18
#define UFS_REG_IS          0x20
#define UFS_REG_IE          0x24
#define UFS_REG_HCS         0x30
#define UFS_REG_HCE         0x34

#define UFS_REG_UTRLBA      0x50
#define UFS_REG_UTRLBAU     0x54
#define UFS_REG_UTRLDBR     0x58
#define UFS_REG_UTRLCLR     0x5C
#define UFS_REG_UTRLRSR     0x60

#define UFS_REG_UTMRLBA     0x70
#define UFS_REG_UTMRLBAU    0x74
#define UFS_REG_UTMRLDBR    0x78
#define UFS_REG_UTMRLRSR    0x80

#define UFS_REG_UICCMD      0x90
#define UFS_REG_UICCMDARG1  0x94
#define UFS_REG_UICCMDARG2  0x98
#define UFS_REG_UICCMDARG3  0x9C

/* HCS bits */
#define UFS_HCS_DP          (1U << 0)
#define UFS_HCS_UTRLRDY     (1U << 1)
#define UFS_HCS_UTMRLRDY    (1U << 2)
#define UFS_HCS_UCRDY       (1U << 3)

/* IS bits */
#define UFS_IS_UCCS         (1U << 10)

/* UIC commands */
#define UFS_UIC_DME_SET     0x02U
#define UFS_UIC_DME_LINKUP  0x16U
#define UFS_PA_LOCAL_TX_LCC 0x155EU

/* UTRD command descriptor offsets (in bytes and 32-bit dwords) */
#define UFS_UCD_RESP_OFF    512U
#define UFS_UCD_RESP_LEN    512U
#define UFS_UCD_PRDT_OFF    1024U
#define UFS_DMA_PAGES       16U
#define UFS_DMA_MAX_BYTES   (UFS_DMA_PAGES * PAGE_SIZE)

#define UFS_CT_STORAGE      (1U << 28)
#define UFS_DD_NONE         (0U << 25)
#define UFS_DD_TO_DEV       (1U << 25)
#define UFS_DD_FROM_DEV     (2U << 25)
#define UFS_OCS_INVALID     0x0FU

#define UFS_TXN_NOP_OUT     0x00U
#define UFS_TXN_COMMAND     0x01U
#define UFS_TXN_NOP_IN      0x20U
#define UFS_TXN_RESPONSE    0x21U

typedef struct {
    u32 dw0;        /* CT[31:28], DD[26:25], I[24] */
    u32 dw1;        /* Reserved / Crypto */
    u32 ocs;        /* Overall Command Status [7:0] */
    u32 dw3;        /* Reserved */
    u32 ucd_lo;
    u32 ucd_hi;
    u16 resp_len;   /* in 32-bit dwords */
    u16 resp_off;   /* in 32-bit dwords */
    u16 prdt_len;   /* number of PRD entries */
    u16 prdt_off;   /* in 32-bit dwords */
} PACKED UfsUtrd;

typedef struct {
    u32 base_lo;
    u32 base_hi;
    u32 reserved;
    u32 size_m1;    /* byte count - 1 */
} PACKED UfsPrd;

_Static_assert(sizeof(UfsUtrd) == 32, "UfsUtrd must be 32 bytes");
_Static_assert(sizeof(UfsPrd) == 16, "UfsPrd must be 16 bytes");

typedef struct {
    KernelMutex lock;
    volatile u8 *mmio;
    u16 vid, did;
    u32 cap, ver;
    u64 utrl_phys;
    UfsUtrd *utrl;
    u64 utmrl_phys;
    u64 ucd_phys;
    u8 *ucd;
    u64 dma_phys[UFS_DMA_PAGES];
    u8 *dma[UFS_DMA_PAGES];
    u32 dma_pages;
    u8  tag;
} UfsCtrl;

typedef struct {
    UfsCtrl *ctrl;
    u8  lun;
    bool no_sync_cache;
    u32 sector_size;
    u64 sector_count;
} UfsLunCtx;

static UfsCtrl   g_ufs;
static UfsLunCtx g_ufs_luns[4];

static inline u32  ufs_r32(volatile u8 *b, u32 off) { return *(volatile u32 *)(b + off); }
static inline void ufs_w32(volatile u8 *b, u32 off, u32 v) { *(volatile u32 *)(b + off) = v; }

static inline u32 bswap32(u32 x) {
    return ((x & 0x000000FFU) << 24) |
           ((x & 0x0000FF00U) << 8)  |
           ((x & 0x00FF0000U) >> 8)  |
           ((x & 0xFF000000U) >> 24);
}

static inline u32 be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static inline u64 be64(const u8 *p) {
    return ((u64)be32(p) << 32) | (u64)be32(p + 4);
}

static void ufs_trim_str(char *dst, const u8 *src, usize n, usize cap) {
    usize p = 0;
    for (usize i = 0; i < n && p + 1 < cap; i++) {
        u8 c = src[i];
        dst[p++] = (c >= 0x20 && c < 0x7F) ? (char)c : ' ';
    }
    while (p > 0 && dst[p - 1] == ' ') p--;
    dst[p] = 0;
}

static bool ufs_uic_cmd(UfsCtrl *c, u32 cmd, u32 arg1, u32 arg2, u32 arg3, u32 *res_arg2) {
    u64 dl = timer_now_ns() + 100000000ULL;
    while (timer_now_ns() < dl) {
        if (ufs_r32(c->mmio, UFS_REG_HCS) & UFS_HCS_UCRDY) break;
        timer_busy_wait_us(50);
    }
    if (!(ufs_r32(c->mmio, UFS_REG_HCS) & UFS_HCS_UCRDY)) return false;

    ufs_w32(c->mmio, UFS_REG_IS, UFS_IS_UCCS);
    ufs_w32(c->mmio, UFS_REG_UICCMDARG1, arg1);
    ufs_w32(c->mmio, UFS_REG_UICCMDARG2, arg2);
    ufs_w32(c->mmio, UFS_REG_UICCMDARG3, arg3);
    __asm__ volatile("mfence" ::: "memory");
    ufs_w32(c->mmio, UFS_REG_UICCMD, cmd);

    dl = timer_now_ns() + 500000000ULL;
    while (timer_now_ns() < dl) {
        if (ufs_r32(c->mmio, UFS_REG_IS) & UFS_IS_UCCS) break;
        timer_busy_wait_us(100);
    }
    if (!(ufs_r32(c->mmio, UFS_REG_IS) & UFS_IS_UCCS)) return false;
    ufs_w32(c->mmio, UFS_REG_IS, UFS_IS_UCCS);
    u32 r2 = ufs_r32(c->mmio, UFS_REG_UICCMDARG2);
    if (res_arg2) *res_arg2 = r2;
    return (r2 & 0xFFU) == 0;
}

static bool ufs_submit_slot0_locked(UfsCtrl *c, u32 timeout_ms, u8 *out_ocs) {
    c->utrl[0].ocs = UFS_OCS_INVALID;
    __asm__ volatile("mfence" ::: "memory");
    ufs_w32(c->mmio, UFS_REG_UTRLDBR, 1U);

    u64 start = timer_now_ns();
    u64 dl = start + (u64)timeout_ms * 1000000ULL;
    for (;;) {
        u64 now = timer_now_ns();
        if (now >= dl) break;
        if (!(ufs_r32(c->mmio, UFS_REG_UTRLDBR) & 1U)) {
            __asm__ volatile("mfence" ::: "memory");
            u8 ocs = (u8)(c->utrl[0].ocs & 0xFFU);
            if (out_ocs) *out_ocs = ocs;
            return ocs == 0;
        }
        u64 elapsed = now - start;
        if (elapsed < 200000ULL) {
            timer_busy_wait_us(20);
        } else if (sched_is_running()) {
            if (elapsed < 5000000ULL) sched_yield();
            else sched_sleep_ms(1);
        } else {
            timer_busy_wait_us(50);
        }
    }
    ufs_w32(c->mmio, UFS_REG_UTRLCLR, ~1U);
    u64 abort_start = timer_now_ns();
    u64 abort_dl = abort_start + 10000000ULL;
    for (;;) {
        u64 now = timer_now_ns();
        if (now >= abort_dl) break;
        if (!(ufs_r32(c->mmio, UFS_REG_UTRLDBR) & 1U)) break;
        u64 elapsed = now - abort_start;
        if (elapsed < 200000ULL) {
            timer_busy_wait_us(20);
        } else if (sched_is_running()) {
            if (elapsed < 5000000ULL) sched_yield();
            else sched_sleep_ms(1);
        } else {
            timer_busy_wait_us(50);
        }
    }
    if (out_ocs) *out_ocs = UFS_OCS_INVALID;
    return false;
}

static bool ufs_nop_out(UfsCtrl *c, u32 timeout_ms) {
    kmutex_lock(&c->lock);
    memset(c->ucd, 0, PAGE_SIZE);
    u8 *req = c->ucd;
    req[0] = UFS_TXN_NOP_OUT;
    req[3] = ++c->tag;

    UfsUtrd *d = &c->utrl[0];
    memset(d, 0, sizeof(*d));
    d->dw0 = UFS_CT_STORAGE | UFS_DD_NONE;
    d->ucd_lo = (u32)(c->ucd_phys & 0xFFFFFFFFULL);
    d->ucd_hi = (u32)(c->ucd_phys >> 32);
    d->resp_off = (u16)(UFS_UCD_RESP_OFF >> 2);
    d->resp_len = (u16)(UFS_UCD_RESP_LEN >> 2);
    d->prdt_off = (u16)(UFS_UCD_PRDT_OFF >> 2);
    d->prdt_len = 0;

    u8 ocs = 0xFF;
    bool ok = ufs_submit_slot0_locked(c, timeout_ms, &ocs);
    u8 rtxn = c->ucd[UFS_UCD_RESP_OFF];
    kmutex_unlock(&c->lock);
    return ok && rtxn == UFS_TXN_NOP_IN;
}

static void ufs_dma_copy_in(UfsCtrl *c, const u8 *src, u32 bytes) {
    u32 off = 0, p = 0;
    while (off < bytes && p < c->dma_pages) {
        u32 chunk = bytes - off;
        if (chunk > PAGE_SIZE) chunk = PAGE_SIZE;
        memcpy(c->dma[p], src + off, chunk);
        off += chunk;
        p++;
    }
}

static void ufs_dma_copy_out(const UfsCtrl *c, u8 *dst, u32 bytes) {
    u32 off = 0, p = 0;
    while (off < bytes && p < c->dma_pages) {
        u32 chunk = bytes - off;
        if (chunk > PAGE_SIZE) chunk = PAGE_SIZE;
        memcpy(dst + off, c->dma[p], chunk);
        off += chunk;
        p++;
    }
}

static bool ufs_scsi_cmd_locked(UfsCtrl *c, u8 lun, const u8 *cdb, usize cdb_len,
                                u32 data_len, bool is_write, u8 *out_status, u32 timeout_ms) {
    u32 max_bytes = c->dma_pages * PAGE_SIZE;
    if (data_len > max_bytes) return false;
    u32 prdt_cnt = (data_len > 0) ? ((data_len + PAGE_SIZE - 1U) / PAGE_SIZE) : 0U;
    if (prdt_cnt > c->dma_pages) return false;
    memset(c->ucd, 0, UFS_UCD_PRDT_OFF + prdt_cnt * sizeof(UfsPrd));
    if (data_len > 0 && !is_write) {
        u32 rem = data_len;
        for (u32 p = 0; p < prdt_cnt; p++) {
            u32 chunk = rem > PAGE_SIZE ? PAGE_SIZE : rem;
            memset(c->dma[p], 0, chunk);
            rem -= chunk;
        }
    }

    u8 *req = c->ucd;
    req[0] = UFS_TXN_COMMAND;
    req[1] = data_len > 0 ? (is_write ? 0x20U /* WRITE */ : 0x40U /* READ */) : 0x00U;
    req[2] = lun;
    req[3] = ++c->tag;
    u32 be_len = bswap32(data_len);
    memcpy(req + 12, &be_len, 4);
    if (cdb_len > 16) cdb_len = 16;
    memcpy(req + 16, cdb, cdb_len);

    UfsUtrd *d = &c->utrl[0];
    memset(d, 0, sizeof(*d));
    u32 dd = (data_len > 0) ? (is_write ? UFS_DD_TO_DEV : UFS_DD_FROM_DEV) : UFS_DD_NONE;
    d->dw0 = UFS_CT_STORAGE | dd;
    d->ucd_lo = (u32)(c->ucd_phys & 0xFFFFFFFFULL);
    d->ucd_hi = (u32)(c->ucd_phys >> 32);
    d->resp_off = (u16)(UFS_UCD_RESP_OFF >> 2);
    d->resp_len = (u16)(UFS_UCD_RESP_LEN >> 2);
    d->prdt_off = (u16)(UFS_UCD_PRDT_OFF >> 2);
    d->prdt_len = (u16)prdt_cnt;

    if (data_len > 0) {
        UfsPrd *prd = (UfsPrd *)(c->ucd + UFS_UCD_PRDT_OFF);
        u32 rem = data_len;
        for (u32 p = 0; p < prdt_cnt; p++) {
            u32 pbytes = rem > PAGE_SIZE ? PAGE_SIZE : rem;
            u32 prdt_bytes = ALIGN_UP(pbytes, 4U);
            if (prdt_bytes > PAGE_SIZE) return false;
            if (prdt_bytes > pbytes) memset(c->dma[p] + pbytes, 0, prdt_bytes - pbytes);
            prd[p].base_lo = (u32)(c->dma_phys[p] & 0xFFFFFFFFULL);
            prd[p].base_hi = (u32)(c->dma_phys[p] >> 32);
            prd[p].reserved = 0;
            prd[p].size_m1 = prdt_bytes - 1U;
            rem -= pbytes;
        }
    }

    u8 ocs = 0xFF;
    bool ok = ufs_submit_slot0_locked(c, timeout_ms, &ocs);
    if (!ok) return false;

    const u8 *resp = c->ucd + UFS_UCD_RESP_OFF;
    if (resp[0] != UFS_TXN_RESPONSE) return false;
    u8 rsp_code = resp[6];
    u8 scsi_status = resp[7];
    if (out_status) *out_status = scsi_status;
    return rsp_code == 0 && scsi_status == 0;
}

static bool ufs_blk_read(void *ctx, u64 lba, u32 count, void *buf) {
    UfsLunCtx *lc = (UfsLunCtx *)ctx;
    UfsCtrl *c = lc->ctrl;
    u32 max_per_cmd = (c->dma_pages * PAGE_SIZE) / lc->sector_size;
    if (max_per_cmd == 0) return false;

    u8 *dst = (u8 *)buf;
    u32 done = 0;
    while (done < count) {
        u32 n = count - done;
        if (n > max_per_cmd) n = max_per_cmd;
        u64 cur_lba = lba + done;
        u32 bytes = n * lc->sector_size;
        u8 cdb[10];
        memset(cdb, 0, sizeof(cdb));
        if (cur_lba <= 0xFFFFFFFFULL) {
            cdb[0] = 0x28U; /* READ(10) */
            cdb[2] = (u8)(cur_lba >> 24);
            cdb[3] = (u8)(cur_lba >> 16);
            cdb[4] = (u8)(cur_lba >> 8);
            cdb[5] = (u8)cur_lba;
            cdb[7] = (u8)(n >> 8);
            cdb[8] = (u8)n;
            kmutex_lock(&c->lock);
            u8 st = 0xFF;
            bool ok = ufs_scsi_cmd_locked(c, lc->lun, cdb, 10, bytes, false, &st, 2000);
            if (ok) ufs_dma_copy_out(c, dst + (usize)done * lc->sector_size, bytes);
            kmutex_unlock(&c->lock);
            if (!ok) return false;
        } else {
            u8 cdb16[16];
            memset(cdb16, 0, sizeof(cdb16));
            cdb16[0] = 0x88U; /* READ(16) */
            for (int i = 0; i < 8; i++) cdb16[2 + i] = (u8)(cur_lba >> (56 - i * 8));
            cdb16[10] = (u8)(n >> 24);
            cdb16[11] = (u8)(n >> 16);
            cdb16[12] = (u8)(n >> 8);
            cdb16[13] = (u8)n;
            kmutex_lock(&c->lock);
            u8 st = 0xFF;
            bool ok = ufs_scsi_cmd_locked(c, lc->lun, cdb16, 16, bytes, false, &st, 2000);
            if (ok) ufs_dma_copy_out(c, dst + (usize)done * lc->sector_size, bytes);
            kmutex_unlock(&c->lock);
            if (!ok) return false;
        }
        done += n;
    }
    return true;
}

static bool ufs_blk_write(void *ctx, u64 lba, u32 count, const void *buf) {
    UfsLunCtx *lc = (UfsLunCtx *)ctx;
    UfsCtrl *c = lc->ctrl;
    u32 max_per_cmd = (c->dma_pages * PAGE_SIZE) / lc->sector_size;
    if (max_per_cmd == 0) return false;

    const u8 *src = (const u8 *)buf;
    u32 done = 0;
    while (done < count) {
        u32 n = count - done;
        if (n > max_per_cmd) n = max_per_cmd;
        u64 cur_lba = lba + done;
        u32 bytes = n * lc->sector_size;
        if (cur_lba <= 0xFFFFFFFFULL) {
            u8 cdb[10];
            memset(cdb, 0, sizeof(cdb));
            cdb[0] = 0x2AU; /* WRITE(10) */
            cdb[2] = (u8)(cur_lba >> 24);
            cdb[3] = (u8)(cur_lba >> 16);
            cdb[4] = (u8)(cur_lba >> 8);
            cdb[5] = (u8)cur_lba;
            cdb[7] = (u8)(n >> 8);
            cdb[8] = (u8)n;
            kmutex_lock(&c->lock);
            ufs_dma_copy_in(c, src + (usize)done * lc->sector_size, bytes);
            u8 st = 0xFF;
            bool ok = ufs_scsi_cmd_locked(c, lc->lun, cdb, 10, bytes, true, &st, 4000);
            kmutex_unlock(&c->lock);
            if (!ok) return false;
        } else {
            u8 cdb16[16];
            memset(cdb16, 0, sizeof(cdb16));
            cdb16[0] = 0x8AU; /* WRITE(16) */
            for (int i = 0; i < 8; i++) cdb16[2 + i] = (u8)(cur_lba >> (56 - i * 8));
            cdb16[10] = (u8)(n >> 24);
            cdb16[11] = (u8)(n >> 16);
            cdb16[12] = (u8)(n >> 8);
            cdb16[13] = (u8)n;
            kmutex_lock(&c->lock);
            ufs_dma_copy_in(c, src + (usize)done * lc->sector_size, bytes);
            u8 st = 0xFF;
            bool ok = ufs_scsi_cmd_locked(c, lc->lun, cdb16, 16, bytes, true, &st, 4000);
            kmutex_unlock(&c->lock);
            if (!ok) return false;
        }
        done += n;
    }
    return true;
}

static bool ufs_blk_flush(void *ctx) {
    UfsLunCtx *lc = (UfsLunCtx *)ctx;
    UfsCtrl *c = lc->ctrl;
    if (lc->no_sync_cache) return true;
    u8 cdb[10];
    memset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x35U; /* SYNCHRONIZE CACHE(10) */

    for (int attempt = 0; attempt < 3; attempt++) {
        kmutex_lock(&c->lock);
        u8 st = 0xFF;
        bool ok = ufs_scsi_cmd_locked(c, lc->lun, cdb, 10, 0, false, &st, 4000);
        const u8 *resp = c->ucd + UFS_UCD_RESP_OFF;
        u8 rsp_hdr = resp[0];
        u16 dseg_len = (u16)(((u16)resp[10] << 8) | resp[11]);
        u8 sk = 0xFF, asc = 0, ascq = 0;
        if (!ok && st == 0x02U && dseg_len >= 16U) {
            u8 sfmt = resp[34] & 0x7FU;
            if (sfmt == 0x70U || sfmt == 0x71U) {
                sk = resp[36] & 0x0FU;
                asc = resp[46];
                ascq = resp[47];
            } else if (sfmt == 0x72U || sfmt == 0x73U) {
                sk = resp[35] & 0x0FU;
                asc = resp[36];
                ascq = resp[37];
            }
        }
        kmutex_unlock(&c->lock);

        if (ok) return true;
        if (st == 0x02U && sk == 0x06U) { /* UNIT ATTENTION: retry */
            timer_busy_wait_us(5000);
            continue;
        }
        if (st == 0x02U && (sk == 0x05U || sk == 0x00U)) { /* ILLEGAL REQUEST / NO SENSE */
            kprintf("[UFS]  lun%u sync cache unsupported (sk=0x%x asc=0x%x ascq=0x%x) - treating as write-through\n",
                    lc->lun, sk, asc, ascq);
            lc->no_sync_cache = true;
            return true;
        }
        kprintf("[UFS]  lun%u sync FAIL (rsp=0x%x st=0x%x sk=0x%x asc=0x%x ascq=0x%x)\n",
                lc->lun, rsp_hdr, st, sk, asc, ascq);
        return false;
    }
    kprintf("[UFS]  lun%u sync FAIL (unit attention persisted)\n", lc->lun);
    return false;
}

static void ufs_probe_lun(UfsCtrl *c, u8 lun) {
    /* 1. TEST UNIT READY (retry up to 3x clearing Unit Attention via REQUEST SENSE) */
    bool ready = false;
    for (int t = 0; t < 3; t++) {
        u8 tur[6] = { 0, 0, 0, 0, 0, 0 };
        u8 st = 0xFF;
        kmutex_lock(&c->lock);
        bool ok = ufs_scsi_cmd_locked(c, lun, tur, 6, 0, false, &st, 1000);
        kmutex_unlock(&c->lock);
        if (ok) { ready = true; break; }
        if (st == 0x02U) {
            u8 rs[6] = { 0x03U, 0, 0, 0, 18, 0 };
            kmutex_lock(&c->lock);
            ufs_scsi_cmd_locked(c, lun, rs, 6, 18, false, NULL, 1000);
            kmutex_unlock(&c->lock);
            timer_busy_wait_us(5000);
        } else {
            break;
        }
    }
    if (!ready) return;

    /* 2. INQUIRY (36 bytes) */
    u8 inq[6] = { 0x12U, 0, 0, 0, 36, 0 };
    u8 inq_buf[36];
    kmutex_lock(&c->lock);
    bool ok = ufs_scsi_cmd_locked(c, lun, inq, 6, 36, false, NULL, 1000);
    if (ok) memcpy(inq_buf, c->dma[0], 36);
    kmutex_unlock(&c->lock);
    if (!ok || (inq_buf[0] & 0x1FU) != 0) return;

    char vendor[12], prod[20], model[48];
    ufs_trim_str(vendor, inq_buf + 8, 8, sizeof(vendor));
    ufs_trim_str(prod, inq_buf + 16, 16, sizeof(prod));
    usize mp = 0;
    for (usize i = 0; vendor[i] && mp + 1 < sizeof(model); i++) model[mp++] = vendor[i];
    if (mp > 0 && prod[0] && mp + 1 < sizeof(model)) model[mp++] = ' ';
    for (usize i = 0; prod[i] && mp + 1 < sizeof(model); i++) model[mp++] = prod[i];
    model[mp] = 0;

    /* 3. READ CAPACITY(10) (+ READ CAPACITY(16) if > 2 TiB) */
    u8 rc10[10] = { 0x25U, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    u8 rc_buf[32];
    kmutex_lock(&c->lock);
    ok = ufs_scsi_cmd_locked(c, lun, rc10, 10, 8, false, NULL, 1000);
    if (ok) memcpy(rc_buf, c->dma[0], 8);
    kmutex_unlock(&c->lock);
    if (!ok) return;

    u64 last_lba = be32(rc_buf);
    u32 sec_sz = be32(rc_buf + 4);
    if (last_lba == 0xFFFFFFFFULL) {
        u8 rc16[16];
        memset(rc16, 0, sizeof(rc16));
        rc16[0] = 0x9EU;
        rc16[1] = 0x10U;
        rc16[13] = 32;
        kmutex_lock(&c->lock);
        ok = ufs_scsi_cmd_locked(c, lun, rc16, 16, 32, false, NULL, 1000);
        if (ok) memcpy(rc_buf, c->dma[0], 32);
        kmutex_unlock(&c->lock);
        if (!ok) return;
        last_lba = be64(rc_buf);
        sec_sz = be32(rc_buf + 8);
    }
    if ((sec_sz != 512U && sec_sz != 4096U) || last_lba == 0) return;

    /* 4. MODE SENSE(6) write-protect check */
    bool read_only = false;
    u8 ms6[6] = { 0x1AU, 0, 0x3FU, 0, 12, 0 };
    u8 ms_buf[12];
    kmutex_lock(&c->lock);
    bool ms_ok = ufs_scsi_cmd_locked(c, lun, ms6, 6, 12, false, NULL, 1000);
    if (ms_ok) memcpy(ms_buf, c->dma[0], 12);
    kmutex_unlock(&c->lock);
    if (ms_ok && (ms_buf[2] & 0x80U)) read_only = true;

    UfsLunCtx *lc = &g_ufs_luns[lun];
    lc->ctrl = c;
    lc->lun = lun;
    lc->sector_size = sec_sz;
    lc->sector_count = last_lba + 1ULL;

    char dname[16];
    dname[0] = 'u'; dname[1] = 'f'; dname[2] = 's'; dname[3] = '0';
    dname[4] = 'l'; dname[5] = (char)('0' + lun); dname[6] = 0;

    blk_register_device_rw(OLIVE_BLK_TYPE_UFS, dname, model[0] ? model : "UFS Flash",
                           sec_sz, lc->sector_count, lc,
                           ufs_blk_read, ufs_blk_write, ufs_blk_flush, read_only);
}

void ufs_init(void) {
    memset(&g_ufs, 0, sizeof(g_ufs));
    kmutex_init(&g_ufs.lock);
    memset(g_ufs_luns, 0, sizeof(g_ufs_luns));

    const PciDevice *dev = NULL;
    u32 n = pci_device_count();
    for (u32 i = 0; i < n; i++) {
        const PciDevice *d = pci_device(i);
        if (d && d->class_code == 0x01 && d->subclass == 0x09 && d->bar[0] != 0) {
            dev = d;
            break;
        }
    }
    if (!dev) return;

    g_ufs.vid = dev->vendor_id;
    g_ufs.did = dev->device_id;

    pci_set_power_d0(dev);
    pci_enable_mmio_busmaster(dev);
    pci_disable_intx(dev);

    usize map_sz = dev->bar_size[0] >= 0x1000 ? (usize)dev->bar_size[0] : 0x1000;
    if (map_sz > 0x10000) map_sz = 0x10000;
    g_ufs.mmio = (volatile u8 *)vmm_map_mmio(dev->bar[0], map_sz);
    if (!g_ufs.mmio) return;

    g_ufs.cap = ufs_r32(g_ufs.mmio, UFS_REG_CAP);
    g_ufs.ver = ufs_r32(g_ufs.mmio, UFS_REG_VER);

    /* Disable interrupts & auto-hibernate (Intel ADL-N quirk) */
    ufs_w32(g_ufs.mmio, UFS_REG_IE, 0U);
    ufs_w32(g_ufs.mmio, UFS_REG_AHIT, 0U);
    ufs_w32(g_ufs.mmio, UFS_REG_IS, ufs_r32(g_ufs.mmio, UFS_REG_IS));

    /* Reset host controller via HCE */
    ufs_w32(g_ufs.mmio, UFS_REG_HCE, 0U);
    u64 dl = timer_now_ns() + 100000000ULL;
    while (timer_now_ns() < dl) {
        if (!(ufs_r32(g_ufs.mmio, UFS_REG_HCE) & 1U)) break;
        timer_busy_wait_us(100);
    }
    ufs_w32(g_ufs.mmio, UFS_REG_HCE, 1U);
    dl = timer_now_ns() + 500000000ULL;
    while (timer_now_ns() < dl) {
        if (ufs_r32(g_ufs.mmio, UFS_REG_HCE) & 1U) break;
        timer_busy_wait_us(100);
    }
    ufs_w32(g_ufs.mmio, UFS_REG_AHIT, 0U);
    ufs_w32(g_ufs.mmio, UFS_REG_IS, ufs_r32(g_ufs.mmio, UFS_REG_IS));

    if (!(ufs_r32(g_ufs.mmio, UFS_REG_HCE) & 1U)) {
        blk_set_ufs_ctrl_info(dev->vendor_id, dev->device_id, g_ufs.ver,
                              ufs_r32(g_ufs.mmio, UFS_REG_HCS),
                              ufs_r32(g_ufs.mmio, UFS_REG_HCE));
        kprintf("[UFS]  %02x:%02x.%u %04x:%04x HCE enable timed out\n",
                dev->bus, dev->dev, dev->func, dev->vendor_id, dev->device_id);
        return;
    }

    /* Intel pre-link-startup quirk: disable PA_LOCAL_TX_LCC_ENABLE */
    if (dev->vendor_id == 0x8086U) {
        (void)ufs_uic_cmd(&g_ufs, UFS_UIC_DME_SET, UFS_PA_LOCAL_TX_LCC << 16, 0U, 0U, NULL);
    }

    /* Perform DME_LINKSTARTUP ONCE (Intel ADL-N quirk: second call harms reliability) */
    u32 ls_arg2 = 0xFFU;
    bool ls_ok = ufs_uic_cmd(&g_ufs, UFS_UIC_DME_LINKUP, 0U, 0U, 0U, &ls_arg2);
    dl = timer_now_ns() + 50000000ULL;
    while (timer_now_ns() < dl) {
        if (ufs_r32(g_ufs.mmio, UFS_REG_HCS) & UFS_HCS_DP) break;
        timer_busy_wait_us(100);
    }
    u32 hcs = ufs_r32(g_ufs.mmio, UFS_REG_HCS);
    u32 hce = ufs_r32(g_ufs.mmio, UFS_REG_HCE);
    blk_set_ufs_ctrl_info(dev->vendor_id, dev->device_id, g_ufs.ver, hcs, hce);

    kprintf("[UFS]  %02x:%02x.%u %04x:%04x UFSHCI v%u.%u link=%s arg2=0x%x hcs=0x%x\n",
            dev->bus, dev->dev, dev->func, dev->vendor_id, dev->device_id,
            (g_ufs.ver >> 8) & 0xFFU, (g_ufs.ver >> 4) & 0x0FU,
            (ls_ok && (hcs & UFS_HCS_DP)) ? "UP" : "DOWN", ls_arg2, hcs);

    if (!ls_ok || !(hcs & UFS_HCS_DP)) return;

    /* Allocate DMA rings & multi-page bounce pool below 4 GiB */
    g_ufs.utrl_phys  = pmm_alloc_zero_below(0x100000000ULL);
    g_ufs.utmrl_phys = pmm_alloc_zero_below(0x100000000ULL);
    g_ufs.ucd_phys   = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_ufs.utrl_phys || !g_ufs.utmrl_phys || !g_ufs.ucd_phys) return;
    g_ufs.dma_pages = 0;
    for (u32 i = 0; i < UFS_DMA_PAGES; i++) {
        u64 pa = pmm_alloc_zero_below(0x100000000ULL);
        if (!pa) break;
        g_ufs.dma_phys[i] = pa;
        g_ufs.dma[i] = (u8 *)phys_to_virt(pa);
        g_ufs.dma_pages++;
    }
    if (g_ufs.dma_pages == 0) return;

    g_ufs.utrl = (UfsUtrd *)phys_to_virt(g_ufs.utrl_phys);
    g_ufs.ucd  = (u8 *)phys_to_virt(g_ufs.ucd_phys);

    ufs_w32(g_ufs.mmio, UFS_REG_UTRLBA,   (u32)(g_ufs.utrl_phys & 0xFFFFFFFFULL));
    ufs_w32(g_ufs.mmio, UFS_REG_UTRLBAU,  (u32)(g_ufs.utrl_phys >> 32));
    ufs_w32(g_ufs.mmio, UFS_REG_UTMRLBA,  (u32)(g_ufs.utmrl_phys & 0xFFFFFFFFULL));
    ufs_w32(g_ufs.mmio, UFS_REG_UTMRLBAU, (u32)(g_ufs.utmrl_phys >> 32));
    __asm__ volatile("mfence" ::: "memory");
    ufs_w32(g_ufs.mmio, UFS_REG_UTRLRSR,  1U);
    ufs_w32(g_ufs.mmio, UFS_REG_UTMRLRSR, 1U);

    dl = timer_now_ns() + 50000000ULL;
    while (timer_now_ns() < dl) {
        if (ufs_r32(g_ufs.mmio, UFS_REG_HCS) & UFS_HCS_UTRLRDY) break;
        timer_busy_wait_us(100);
    }
    if (!(ufs_r32(g_ufs.mmio, UFS_REG_HCS) & UFS_HCS_UTRLRDY)) {
        kprintf("[UFS]  UTRLRDY timeout (hcs=0x%x)\n", ufs_r32(g_ufs.mmio, UFS_REG_HCS));
        return;
    }

    /* Send NOP OUT (up to 5 retries x 200ms per Intel ADL quirk) */
    bool nop_ok = false;
    for (int i = 0; i < 5; i++) {
        if (ufs_nop_out(&g_ufs, 200U)) { nop_ok = true; break; }
        timer_busy_wait_us(10000);
    }
    if (!nop_ok) {
        kprintf("[UFS]  NOP OUT handshake timed out\n");
        return;
    }

    /* Probe LUNs 0..3 read-only */
    for (u8 lun = 0; lun < 4; lun++) {
        ufs_probe_lun(&g_ufs, lun);
    }
}

bool ufs_selftest(void) {
    if (sizeof(UfsUtrd) != 32U || sizeof(UfsPrd) != 16U) return false;
    u32 dw0 = UFS_CT_STORAGE | UFS_DD_FROM_DEV;
    if (dw0 != ((1U << 28) | (2U << 25))) return false;
    if ((UFS_UCD_RESP_OFF >> 2) != 128U) return false;
    if ((UFS_UCD_RESP_LEN >> 2) != 128U) return false;
    if ((UFS_UCD_PRDT_OFF >> 2) != 256U) return false;
    if (UFS_UCD_PRDT_OFF + UFS_DMA_PAGES * sizeof(UfsPrd) > PAGE_SIZE) return false;
    if (bswap32(4096U) != 0x00100000U) return false;
    return true;
}
