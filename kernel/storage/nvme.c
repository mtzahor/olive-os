#include "nvme.h"
#include "blk.h"
#include "pci/pci.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "time/timer.h"
#include "sync/mutex.h"
#include "console/kprintf.h"
#include "lib/string.h"

/* NVMe Register Offsets */
#define NVME_REG_CAP    0x00  /* u64 */
#define NVME_REG_VS     0x08  /* u32 */
#define NVME_REG_CC     0x14  /* u32 */
#define NVME_REG_CSTS   0x1C  /* u32 */
#define NVME_REG_AQA    0x24  /* u32 */
#define NVME_REG_ASQ    0x28  /* u64 */
#define NVME_REG_ACQ    0x30  /* u64 */

#define NVME_Q_DEPTH    32U
#define MAX_NVME_CTRLS  2
#define NVME_DMA_PAGES  16U

typedef struct {
    u32 cdw0;
    u32 nsid;
    u32 cdw2;
    u32 cdw3;
    u64 mptr;
    u64 prp1;
    u64 prp2;
    u32 cdw10;
    u32 cdw11;
    u32 cdw12;
    u32 cdw13;
    u32 cdw14;
    u32 cdw15;
} PACKED NvmeSqe;

typedef struct {
    u32 dw0;
    u32 dw1;
    u16 sq_head;
    u16 sq_id;
    u16 cid;
    u16 status;
} PACKED NvmeCqe;

_Static_assert(sizeof(NvmeSqe) == 64, "NvmeSqe must be 64 bytes");
_Static_assert(sizeof(NvmeCqe) == 16, "NvmeCqe must be 16 bytes");

typedef struct {
    KernelMutex lock;
    bool present;
    u8   index;
    volatile u8 *mmio;
    u32  dstrd;
    u32  to_ms;

    u64      asq_phys, acq_phys;
    NvmeSqe *asq;
    NvmeCqe *acq;
    u16      asq_tail, acq_head;
    u8       acq_phase;

    u64      iosq_phys, iocq_phys;
    NvmeSqe *iosq;
    NvmeCqe *iocq;
    u16      iosq_tail, iocq_head;
    u8       iocq_phase;

    u64      prp_list_phys;
    u64     *prp_list;
    u64      dma_phys[NVME_DMA_PAGES];
    u8      *dma[NVME_DMA_PAGES];
    u32      dma_pages;
    u16      next_cid;
    char     model[48];
} NvmeCtrl;

typedef struct {
    NvmeCtrl *ctrl;
    u32 nsid;
    u32 sector_size;
    u64 sector_count;
} NvmeNsCtx;

static NvmeCtrl  g_nvme[MAX_NVME_CTRLS];
static NvmeNsCtx g_ns[MAX_NVME_CTRLS * 4];
static u32       g_nvme_count = 0;

static inline u32  nr32(volatile u8 *b, u32 off) { return *(volatile u32 *)(b + off); }
static inline void nw32(volatile u8 *b, u32 off, u32 v) { *(volatile u32 *)(b + off) = v; }
static inline u64  nr64(volatile u8 *b, u32 off) {
    return (u64)nr32(b, off) | ((u64)nr32(b, off + 4) << 32);
}
static inline void nw64(volatile u8 *b, u32 off, u64 v) {
    nw32(b, off, (u32)v);
    nw32(b, off + 4, (u32)(v >> 32));
}

static void nvme_ring_sq_db(NvmeCtrl *c, u16 qid, u16 tail) {
    u32 off = 0x1000U + (u32)(2U * qid) * (4U << c->dstrd);
    nw32(c->mmio, off, tail);
}

static void nvme_ring_cq_db(NvmeCtrl *c, u16 qid, u16 head) {
    u32 off = 0x1000U + (u32)(2U * qid + 1U) * (4U << c->dstrd);
    nw32(c->mmio, off, head);
}

static bool nvme_submit_locked(NvmeCtrl *c, u16 qid, NvmeSqe *sq, NvmeCqe *cq,
                               u16 *sq_tail, u16 *cq_head, u8 *cq_phase,
                               const NvmeSqe *cmd, u32 timeout_ms) {
    u16 cid = ++c->next_cid;
    NvmeSqe *slot = &sq[*sq_tail];
    *slot = *cmd;
    slot->cdw0 = (slot->cdw0 & 0x0000FFFFU) | ((u32)cid << 16);
    *sq_tail = (u16)((*sq_tail + 1U) % NVME_Q_DEPTH);
    __asm__ volatile("mfence" ::: "memory");
    nvme_ring_sq_db(c, qid, *sq_tail);

    u64 start = timer_now_ns();
    u64 dl = start + (u64)timeout_ms * 1000000ULL;
    for (;;) {
        u64 now = timer_now_ns();
        if (now >= dl) break;
        volatile NvmeCqe *ce = &cq[*cq_head];
        u16 st = ce->status;
        if ((st & 1U) == *cq_phase) {
            __asm__ volatile("lfence" ::: "memory");
            u16 sc = (u16)((st >> 1) & 0x7FFFU);
            u16 ce_cid = ce->cid;
            *cq_head = (u16)((*cq_head + 1U) % NVME_Q_DEPTH);
            if (*cq_head == 0) *cq_phase ^= 1U;
            nvme_ring_cq_db(c, qid, *cq_head);
            if (ce_cid != cid) continue; /* discard stale late completion */
            return sc == 0;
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
    return false;
}

static bool nvme_admin_cmd(NvmeCtrl *c, const NvmeSqe *cmd, u32 timeout_ms) {
    kmutex_lock(&c->lock);
    bool ok = nvme_submit_locked(c, 0, c->asq, c->acq,
                                 &c->asq_tail, &c->acq_head, &c->acq_phase,
                                 cmd, timeout_ms);
    kmutex_unlock(&c->lock);
    return ok;
}

static bool nvme_blk_read(void *ctx, u64 lba, u32 count, void *buf) {
    NvmeNsCtx *ns = (NvmeNsCtx *)ctx;
    NvmeCtrl *c = ns->ctrl;
    if (count == 0 || lba >= ns->sector_count || (u64)count > ns->sector_count - lba) {
        return false;
    }
    u32 usable_pages = c->prp_list ? c->dma_pages : (c->dma_pages > 2U ? 2U : c->dma_pages);
    u32 max_per_cmd = (usable_pages * PAGE_SIZE) / ns->sector_size;
    if (max_per_cmd == 0) return false;

    u8 *dst = (u8 *)buf;
    u32 done = 0;
    while (done < count) {
        u32 n = count - done;
        if (n > max_per_cmd) n = max_per_cmd;
        u64 cur_lba = lba + done;
        u32 bytes = n * ns->sector_size;
        u32 npages = (bytes + PAGE_SIZE - 1U) / PAGE_SIZE;

        NvmeSqe cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.cdw0 = 0x02U; /* NVM Read */
        cmd.nsid = ns->nsid;
        cmd.prp1 = c->dma_phys[0];
        if (npages == 1U) cmd.prp2 = 0;
        else if (npages == 2U) cmd.prp2 = c->dma_phys[1];
        else cmd.prp2 = c->prp_list_phys;
        cmd.cdw10 = (u32)(cur_lba & 0xFFFFFFFFULL);
        cmd.cdw11 = (u32)(cur_lba >> 32);
        cmd.cdw12 = n - 1U;

        kmutex_lock(&c->lock);
        if (npages > 2U) {
            for (u32 p = 1; p < npages; p++) c->prp_list[p - 1U] = c->dma_phys[p];
        }
        bool ok = nvme_submit_locked(c, 1, c->iosq, c->iocq,
                                     &c->iosq_tail, &c->iocq_head, &c->iocq_phase,
                                     &cmd, 2000U);
        if (ok) {
            u32 off = 0;
            for (u32 p = 0; p < npages && off < bytes; p++) {
                u32 chunk = bytes - off;
                if (chunk > PAGE_SIZE) chunk = PAGE_SIZE;
                memcpy(dst + (usize)done * ns->sector_size + off, c->dma[p], chunk);
                off += chunk;
            }
        }
        kmutex_unlock(&c->lock);
        if (!ok) return false;
        done += n;
    }
    return true;
}

static bool nvme_blk_write(void *ctx, u64 lba, u32 count, const void *buf) {
    NvmeNsCtx *ns = (NvmeNsCtx *)ctx;
    NvmeCtrl *c = ns->ctrl;
    if (count == 0 || lba >= ns->sector_count || (u64)count > ns->sector_count - lba) {
        return false;
    }
    u32 usable_pages = c->prp_list ? c->dma_pages : (c->dma_pages > 2U ? 2U : c->dma_pages);
    u32 max_per_cmd = (usable_pages * PAGE_SIZE) / ns->sector_size;
    if (max_per_cmd == 0) return false;

    const u8 *src = (const u8 *)buf;
    u32 done = 0;
    while (done < count) {
        u32 n = count - done;
        if (n > max_per_cmd) n = max_per_cmd;
        u64 cur_lba = lba + done;
        u32 bytes = n * ns->sector_size;
        u32 npages = (bytes + PAGE_SIZE - 1U) / PAGE_SIZE;

        NvmeSqe cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.cdw0 = 0x01U; /* NVM Write */
        cmd.nsid = ns->nsid;
        cmd.prp1 = c->dma_phys[0];
        if (npages == 1U) cmd.prp2 = 0;
        else if (npages == 2U) cmd.prp2 = c->dma_phys[1];
        else cmd.prp2 = c->prp_list_phys;
        cmd.cdw10 = (u32)(cur_lba & 0xFFFFFFFFULL);
        cmd.cdw11 = (u32)(cur_lba >> 32);
        cmd.cdw12 = n - 1U;

        kmutex_lock(&c->lock);
        if (npages > 2U) {
            for (u32 p = 1; p < npages; p++) c->prp_list[p - 1U] = c->dma_phys[p];
        }
        u32 off = 0;
        for (u32 p = 0; p < npages && off < bytes; p++) {
            u32 chunk = bytes - off;
            if (chunk > PAGE_SIZE) chunk = PAGE_SIZE;
            memcpy(c->dma[p], src + (usize)done * ns->sector_size + off, chunk);
            off += chunk;
        }
        bool ok = nvme_submit_locked(c, 1, c->iosq, c->iocq,
                                     &c->iosq_tail, &c->iocq_head, &c->iocq_phase,
                                     &cmd, 4000U);
        kmutex_unlock(&c->lock);
        if (!ok) return false;
        done += n;
    }
    return true;
}

static bool nvme_blk_flush(void *ctx) {
    NvmeNsCtx *ns = (NvmeNsCtx *)ctx;
    NvmeCtrl *c = ns->ctrl;
    NvmeSqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = 0x00U; /* NVM Flush */
    cmd.nsid = ns->nsid;
    kmutex_lock(&c->lock);
    bool ok = nvme_submit_locked(c, 1, c->iosq, c->iocq,
                                 &c->iosq_tail, &c->iocq_head, &c->iocq_phase,
                                 &cmd, 4000U);
    kmutex_unlock(&c->lock);
    if (!ok) {
        kprintf("[NVMe] ctrl%u ns%u FLUSH FAIL\n", c->index, ns->nsid);
    }
    return ok;
}

static void nvme_trim_model(char *dst, const u8 *src, usize n, usize cap) {
    usize p = 0;
    for (usize i = 0; i < n && p + 1 < cap; i++) {
        u8 c = src[i];
        dst[p++] = (c >= 0x20 && c < 0x7F) ? (char)c : ' ';
    }
    while (p > 0 && dst[p - 1] == ' ') p--;
    dst[p] = 0;
}

static void nvme_init_one(const PciDevice *dev) {
    if (g_nvme_count >= MAX_NVME_CTRLS || !dev || dev->bar[0] == 0) return;

    NvmeCtrl *c = &g_nvme[g_nvme_count];
    memset(c, 0, sizeof(*c));
    kmutex_init(&c->lock);
    c->index = (u8)g_nvme_count;

    pci_set_power_d0(dev);
    pci_enable_mmio_busmaster(dev);
    pci_disable_intx(dev);

    usize map_sz = dev->bar_size[0] >= 0x4000 ? (usize)dev->bar_size[0] : 0x4000;
    if (map_sz > 0x100000) map_sz = 0x100000;
    c->mmio = (volatile u8 *)vmm_map_mmio(dev->bar[0], map_sz);
    if (!c->mmio) return;

    u64 cap = nr64(c->mmio, NVME_REG_CAP);
    u32 vs = nr32(c->mmio, NVME_REG_VS);
    c->dstrd = (u32)((cap >> 32) & 0x0FU);
    c->to_ms = (u32)(((cap >> 24) & 0xFFU) * 500U);
    if (c->to_ms < 1000U) c->to_ms = 1000U;

    /* Disable controller and wait for RDY=0 */
    nw32(c->mmio, NVME_REG_CC, nr32(c->mmio, NVME_REG_CC) & ~1U);
    u64 dl = timer_now_ns() + (u64)c->to_ms * 1000000ULL;
    while (timer_now_ns() < dl) {
        if (!(nr32(c->mmio, NVME_REG_CSTS) & 1U)) break;
        timer_busy_wait_us(100);
    }
    if (nr32(c->mmio, NVME_REG_CSTS) & 1U) {
        kprintf("[NVMe] %02x:%02x.%u controller failed to disable (RDY=1)\n", dev->bus, dev->dev, dev->func);
        return;
    }

    c->asq_phys  = pmm_alloc_zero_below(0x100000000ULL);
    c->acq_phys  = pmm_alloc_zero_below(0x100000000ULL);
    c->iosq_phys = pmm_alloc_zero_below(0x100000000ULL);
    c->iocq_phys = pmm_alloc_zero_below(0x100000000ULL);
    c->prp_list_phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!c->asq_phys || !c->acq_phys || !c->iosq_phys || !c->iocq_phys) return;
    if (c->prp_list_phys) c->prp_list = (u64 *)phys_to_virt(c->prp_list_phys);
    c->dma_pages = 0;
    for (u32 i = 0; i < NVME_DMA_PAGES; i++) {
        u64 pa = pmm_alloc_zero_below(0x100000000ULL);
        if (!pa) break;
        c->dma_phys[i] = pa;
        c->dma[i] = (u8 *)phys_to_virt(pa);
        c->dma_pages++;
    }
    if (c->dma_pages == 0) return;

    c->asq  = (NvmeSqe *)phys_to_virt(c->asq_phys);
    c->acq  = (NvmeCqe *)phys_to_virt(c->acq_phys);
    c->iosq = (NvmeSqe *)phys_to_virt(c->iosq_phys);
    c->iocq = (NvmeCqe *)phys_to_virt(c->iocq_phys);
    c->acq_phase = 1;
    c->iocq_phase = 1;

    nw32(c->mmio, NVME_REG_AQA, ((NVME_Q_DEPTH - 1U) << 16) | (NVME_Q_DEPTH - 1U));
    nw64(c->mmio, NVME_REG_ASQ, c->asq_phys);
    nw64(c->mmio, NVME_REG_ACQ, c->acq_phys);
    __asm__ volatile("mfence" ::: "memory");
    nw32(c->mmio, NVME_REG_CC, 0x00460001U); /* IOSQES=6, IOCQES=4, MPS=0, EN=1 */

    dl = timer_now_ns() + (u64)c->to_ms * 1000000ULL;
    while (timer_now_ns() < dl) {
        u32 csts = nr32(c->mmio, NVME_REG_CSTS);
        if (csts & 2U) {
            kprintf("[NVMe] %02x:%02x.%u fatal status CFS=1\n", dev->bus, dev->dev, dev->func);
            return;
        }
        if (csts & 1U) break;
        timer_busy_wait_us(100);
    }
    if (!(nr32(c->mmio, NVME_REG_CSTS) & 1U)) return;

    /* Identify Controller (CNS=1) */
    NvmeSqe id;
    memset(&id, 0, sizeof(id));
    id.cdw0 = 0x06U;
    id.prp1 = c->dma_phys[0];
    id.cdw10 = 1U;
    if (!nvme_admin_cmd(c, &id, 1500U)) {
        kprintf("[NVMe] %02x:%02x.%u Identify Controller failed\n", dev->bus, dev->dev, dev->func);
        return;
    }
    nvme_trim_model(c->model, c->dma[0] + 24, 40, sizeof(c->model));
    u8 mdts = c->dma[0][77];
    if (mdts != 0 && mdts < 12U) {
        u32 max_mdts_pages = 1U << mdts;
        if (max_mdts_pages < c->dma_pages) c->dma_pages = max_mdts_pages;
    }
    u32 nn = *(const u32 *)(c->dma[0] + 516);
    if (nn > 4U) nn = 4U;

    /* Create I/O CQ (QID=1) and I/O SQ (QID=1) */
    NvmeSqe ccq;
    memset(&ccq, 0, sizeof(ccq));
    ccq.cdw0 = 0x05U;
    ccq.prp1 = c->iocq_phys;
    ccq.cdw10 = ((NVME_Q_DEPTH - 1U) << 16) | 1U;
    ccq.cdw11 = 1U; /* Physically Contiguous, no IRQ */
    if (!nvme_admin_cmd(c, &ccq, 1500U)) return;

    NvmeSqe csq;
    memset(&csq, 0, sizeof(csq));
    csq.cdw0 = 0x01U;
    csq.prp1 = c->iosq_phys;
    csq.cdw10 = ((NVME_Q_DEPTH - 1U) << 16) | 1U;
    csq.cdw11 = (1U << 16) | 1U; /* CQID=1, Physically Contiguous */
    if (!nvme_admin_cmd(c, &csq, 1500U)) return;

    c->present = true;
    g_nvme_count++;
    kprintf("[NVMe] %02x:%02x.%u %04x:%04x v%u.%u (%s, nn=%u)\n",
            dev->bus, dev->dev, dev->func, dev->vendor_id, dev->device_id,
            (vs >> 16) & 0xFFFFU, (vs >> 8) & 0xFFU,
            c->model[0] ? c->model : "NVMe SSD", nn);

    for (u32 nsid = 1; nsid <= nn; nsid++) {
        NvmeSqe idns;
        memset(&idns, 0, sizeof(idns));
        idns.cdw0 = 0x06U;
        idns.nsid = nsid;
        idns.prp1 = c->dma_phys[0];
        idns.cdw10 = 0U;
        if (!nvme_admin_cmd(c, &idns, 1500U)) continue;

        u64 nsze = *(const u64 *)(c->dma[0] + 0);
        if (nsze == 0) continue;
        u8 flbas = c->dma[0][26] & 0x0FU;
        u32 lbaf = *(const u32 *)(c->dma[0] + 128 + (usize)flbas * 4U);
        u8 lbads = (u8)((lbaf >> 16) & 0xFFU);
        if (lbads < 9 || lbads > 12) continue;
        u32 sec_sz = 1U << lbads;

        NvmeNsCtx *ns = &g_ns[(usize)c->index * 4U + (nsid - 1U)];
        ns->ctrl = c;
        ns->nsid = nsid;
        ns->sector_size = sec_sz;
        ns->sector_count = nsze;

        char dname[16];
        dname[0] = 'n'; dname[1] = 'v'; dname[2] = 'm'; dname[3] = 'e';
        dname[4] = (char)('0' + c->index);
        dname[5] = 'n';
        dname[6] = (char)('0' + nsid);
        dname[7] = 0;

        blk_register_device_rw(OLIVE_BLK_TYPE_NVME, dname, c->model[0] ? c->model : "NVMe SSD",
                               sec_sz, nsze, ns,
                               nvme_blk_read, nvme_blk_write, nvme_blk_flush, false);
    }
}

void nvme_init(void) {
    memset(g_nvme, 0, sizeof(g_nvme));
    memset(g_ns, 0, sizeof(g_ns));
    g_nvme_count = 0;

    u32 n = pci_device_count();
    for (u32 i = 0; i < n; i++) {
        const PciDevice *d = pci_device(i);
        if (d && d->class_code == 0x01 && d->subclass == 0x08 && d->prog_if == 0x02) {
            nvme_init_one(d);
        }
    }
}
