#include "e1000.h"
#include "pci/pci.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "sync/spinlock.h"
#include "time/timer.h"
#include "console/kprintf.h"
#include "lib/string.h"

/* Intel PRO/1000 (e1000 / e1000e 82574L) MMIO Register Offsets */
#define E1000_CTRL      0x0000
#define E1000_STATUS    0x0008
#define E1000_EERD      0x0014
#define E1000_IMS       0x00D0
#define E1000_IMC       0x00D8
#define E1000_RCTL      0x0100
#define E1000_TCTL      0x0400
#define E1000_TIPG      0x0410
#define E1000_RDBAL     0x2800
#define E1000_RDBAH     0x2804
#define E1000_RDLEN     0x2808
#define E1000_RDH       0x2810
#define E1000_RDT       0x2818
#define E1000_TDBAL     0x3800
#define E1000_TDBAH     0x3804
#define E1000_TDLEN     0x3808
#define E1000_TDH       0x3810
#define E1000_TDT       0x3818
#define E1000_MTA       0x5200
#define E1000_RAL0      0x5400
#define E1000_RAH0      0x5404

#define E1000_NUM_RX    32
#define E1000_NUM_TX    32
#define E1000_BUF_SZ    2048

typedef struct {
    u64 addr;
    u16 length;
    u16 checksum;
    u8  status;
    u8  errors;
    u16 special;
} PACKED E1000RxDesc;

typedef struct {
    u64 addr;
    u16 length;
    u8  cso;
    u8  cmd;
    u8  status;
    u8  css;
    u16 special;
} PACKED E1000TxDesc;

static Spinlock g_tx_lock = SPINLOCK_INIT;
static Spinlock g_rx_lock = SPINLOCK_INIT;
static volatile u8 *g_mmio = NULL;
static bool g_present = false;
static u16  g_vid = 0;
static u16  g_pid = 0;
static u8   g_mac[6];
static const char *g_name = "none";

static volatile E1000RxDesc *g_rx_descs = NULL;
static volatile E1000TxDesc *g_tx_descs = NULL;
static u8  *g_rx_bufs[E1000_NUM_RX];
static u8  *g_tx_bufs[E1000_NUM_TX];
static u32  g_rx_cur = 0;
static u32  g_tx_cur = 0;
static u64  g_tx_pkts = 0;
static u64  g_rx_pkts = 0;

static inline u32 r32(u32 off) { return *(volatile u32 *)(g_mmio + off); }
static inline void w32(u32 off, u32 val) { *(volatile u32 *)(g_mmio + off) = val; }

static bool is_supported_e1000(const PciDevice *d) {
    if (!d || d->vendor_id != 0x8086 || d->class_code != 0x02 || d->subclass != 0x00) {
        return false;
    }
    switch (d->device_id) {
    case 0x10D3: /* 82574L (QEMU q35 e1000e default) */
    case 0x100E: /* 82540EM (QEMU e1000) */
    case 0x100F: /* 82545EM */
    case 0x10EA: /* 82577LM */
    case 0x10F5: /* 82567LM */
    case 0x153A: /* I217-LM */
    case 0x15B7: /* I219-LM */
    case 0x15B8: /* I219-V */
        return true;
    default:
        return false;
    }
}

static bool eeprom_read(u8 addr, u16 *out) {
    /* Try 82574/e1000e EERD layout first (addr << 2, done = bit 1) */
    w32(E1000_EERD, ((u32)addr << 2) | 1U);
    for (int i = 0; i < 200; i++) {
        u32 v = r32(E1000_EERD);
        if (v & (1U << 1)) { *out = (u16)(v >> 16); return true; }
        timer_busy_wait_us(50);
    }
    /* Fallback to legacy e1000 layout (addr << 8, done = bit 4) */
    w32(E1000_EERD, ((u32)addr << 8) | 1U);
    for (int i = 0; i < 200; i++) {
        u32 v = r32(E1000_EERD);
        if (v & (1U << 4)) { *out = (u16)(v >> 16); return true; }
        timer_busy_wait_us(50);
    }
    return false;
}

static void read_mac_address(void) {
    u32 ral = r32(E1000_RAL0);
    u32 rah = r32(E1000_RAH0);
    if (ral != 0 || (rah & 0xFFFFU) != 0) {
        g_mac[0] = (u8)(ral & 0xFF);
        g_mac[1] = (u8)((ral >> 8) & 0xFF);
        g_mac[2] = (u8)((ral >> 16) & 0xFF);
        g_mac[3] = (u8)((ral >> 24) & 0xFF);
        g_mac[4] = (u8)(rah & 0xFF);
        g_mac[5] = (u8)((rah >> 8) & 0xFF);
        return;
    }
    u16 w0 = 0, w1 = 0, w2 = 0;
    if (eeprom_read(0, &w0) && eeprom_read(1, &w1) && eeprom_read(2, &w2)) {
        g_mac[0] = (u8)(w0 & 0xFF); g_mac[1] = (u8)(w0 >> 8);
        g_mac[2] = (u8)(w1 & 0xFF); g_mac[3] = (u8)(w1 >> 8);
        g_mac[4] = (u8)(w2 & 0xFF); g_mac[5] = (u8)(w2 >> 8);
        return;
    }
    /* Deterministic fallback MAC */
    g_mac[0] = 0x52; g_mac[1] = 0x54; g_mac[2] = 0x00;
    g_mac[3] = 0x12; g_mac[4] = 0x34; g_mac[5] = 0x56;
}

bool e1000_init(void) {
    const PciDevice *dev = NULL;
    u32 n = pci_device_count();
    for (u32 i = 0; i < n; i++) {
        const PciDevice *cand = pci_device(i);
        if (is_supported_e1000(cand) && cand->bar[0] != 0 && !cand->bar_is_io[0]) {
            dev = cand;
            break;
        }
    }
    if (!dev) return false;

    pci_enable_mmio_busmaster(dev);
    g_mmio = (volatile u8 *)vmm_map_mmio(dev->bar[0], 0x20000);
    if (!g_mmio) return false;

    g_vid = dev->vendor_id;
    g_pid = dev->device_id;
    g_name = (g_pid == 0x10D3) ? "Intel e1000e (82574L)" : "Intel e1000";

    /* Disable interrupts & reset NIC */
    w32(E1000_IMC, 0xFFFFFFFFU);
    u32 ctrl = r32(E1000_CTRL);
    w32(E1000_CTRL, ctrl | (1U << 26)); /* RST */
    timer_busy_wait_us(15000);
    w32(E1000_IMC, 0xFFFFFFFFU);

    read_mac_address();
    /* Re-program RAL0/RAH0 with AV bit set */
    w32(E1000_RAL0, (u32)g_mac[0] | ((u32)g_mac[1] << 8) | ((u32)g_mac[2] << 16) | ((u32)g_mac[3] << 24));
    w32(E1000_RAH0, (u32)g_mac[4] | ((u32)g_mac[5] << 8) | (1U << 31));

    /* Set Link Up (SLU=bit 6), clear LRST/VME/PHY_RST */
    ctrl = r32(E1000_CTRL);
    ctrl |= (1U << 6); /* SLU */
    ctrl &= ~((1U << 3) | (1U << 30) | (1U << 31));
    w32(E1000_CTRL, ctrl);

    /* Clear Multicast Table Array */
    for (u32 i = 0; i < 128; i++) w32(E1000_MTA + i * 4, 0);

    /* Allocate RX/TX descriptor rings & 2 KiB packet buffers below 4 GiB */
    u64 rx_desc_phys = pmm_alloc_zero_below(0x100000000ULL);
    u64 tx_desc_phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!rx_desc_phys || !tx_desc_phys) return false;

    g_rx_descs = (volatile E1000RxDesc *)phys_to_virt(rx_desc_phys);
    g_tx_descs = (volatile E1000TxDesc *)phys_to_virt(tx_desc_phys);

    for (u32 i = 0; i < E1000_NUM_RX; i += 2) {
        u64 p = pmm_alloc_zero_below(0x100000000ULL);
        if (!p) return false;
        g_rx_bufs[i]     = (u8 *)phys_to_virt(p);
        g_rx_bufs[i + 1] = (u8 *)phys_to_virt(p + E1000_BUF_SZ);
        g_rx_descs[i].addr     = p;
        g_rx_descs[i + 1].addr = p + E1000_BUF_SZ;
    }
    for (u32 i = 0; i < E1000_NUM_TX; i += 2) {
        u64 p = pmm_alloc_zero_below(0x100000000ULL);
        if (!p) return false;
        g_tx_bufs[i]     = (u8 *)phys_to_virt(p);
        g_tx_bufs[i + 1] = (u8 *)phys_to_virt(p + E1000_BUF_SZ);
        g_tx_descs[i].addr     = p;
        g_tx_descs[i + 1].addr = p + E1000_BUF_SZ;
        g_tx_descs[i].status     = 1; /* DD: ready */
        g_tx_descs[i + 1].status = 1;
    }

    /* Setup RX ring */
    w32(E1000_RDBAL, (u32)(rx_desc_phys & 0xFFFFFFFFULL));
    w32(E1000_RDBAH, (u32)(rx_desc_phys >> 32));
    w32(E1000_RDLEN, E1000_NUM_RX * (u32)sizeof(E1000RxDesc));
    w32(E1000_RDH, 0);
    w32(E1000_RDT, E1000_NUM_RX - 1);
    g_rx_cur = 0;
    /* RCTL: EN(1) | SBP(2) | UPE(3) | MPE(4) | BAM(15) | BSIZE=2048(0) | SECRC(26) */
    w32(E1000_RCTL, (1U << 1) | (1U << 4) | (1U << 15) | (1U << 26));

    /* Setup TX ring */
    w32(E1000_TDBAL, (u32)(tx_desc_phys & 0xFFFFFFFFULL));
    w32(E1000_TDBAH, (u32)(tx_desc_phys >> 32));
    w32(E1000_TDLEN, E1000_NUM_TX * (u32)sizeof(E1000TxDesc));
    w32(E1000_TDH, 0);
    w32(E1000_TDT, 0);
    g_tx_cur = 0;
    /* TCTL: EN(1) | PSP(3) | CT=0x10(4) | COLD=0x40(12) */
    w32(E1000_TCTL, (1U << 1) | (1U << 3) | (0x10U << 4) | (0x40U << 12));
    w32(E1000_TIPG, 0x0060200AU);

    g_present = true;
    kprintf("[NET]  %s online at %02x:%02x.%u mac=%02x:%02x:%02x:%02x:%02x:%02x link=%u\n",
            g_name, dev->bus, dev->dev, dev->func,
            g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5],
            e1000_link_up() ? 1U : 0U);
    return true;
}

bool e1000_present(void) { return g_present; }
bool e1000_link_up(void) { return g_present && ((r32(E1000_STATUS) & (1U << 1)) != 0); }
void e1000_get_mac(u8 mac[6]) { memcpy(mac, g_mac, 6); }
u16  e1000_vendor_id(void) { return g_vid; }
u16  e1000_device_id(void) { return g_pid; }
const char *e1000_name(void) { return g_name; }
u64  e1000_tx_packets(void) { return g_tx_pkts; }
u64  e1000_rx_packets(void) { return g_rx_pkts; }

i64 e1000_tx(const u8 *frame, usize len) {
    if (!g_present || !frame || len < 14 || len > 1518) return -1;
    u64 flags = spin_lock_irqsave(&g_tx_lock);
    u32 idx = g_tx_cur;
    volatile E1000TxDesc *d = &g_tx_descs[idx];

    /* Wait briefly for descriptor completion if ring wrapped */
    for (int i = 0; i < 200 && !(d->status & 1U); i++) {
        timer_busy_wait_us(50);
    }
    if (!(d->status & 1U)) {
        spin_unlock_irqrestore(&g_tx_lock, flags);
        return -1;
    }
    memcpy(g_tx_bufs[idx], frame, len);
    d->length = (u16)len;
    d->cmd = (1U << 0) | (1U << 1) | (1U << 3); /* EOP | IFCS | RS */
    d->status = 0;
    __asm__ volatile("mfence" ::: "memory");

    g_tx_cur = (idx + 1) % E1000_NUM_TX;
    w32(E1000_TDT, g_tx_cur);
    g_tx_pkts++;
    spin_unlock_irqrestore(&g_tx_lock, flags);
    return (i64)len;
}

i64 e1000_rx(u8 *out, usize max_len) {
    if (!g_present || !out || max_len == 0) return 0;
    u64 flags = spin_lock_irqsave(&g_rx_lock);
    u32 idx = g_rx_cur;
    volatile E1000RxDesc *d = &g_rx_descs[idx];
    u8 st = d->status;
    if (!(st & 1U)) {
        spin_unlock_irqrestore(&g_rx_lock, flags);
        return 0;
    }
    u8 err = d->errors;
    u16 flen = d->length;
    bool valid = ((st & 2U) != 0) && (err == 0);
    if (flen > E1000_BUF_SZ) flen = E1000_BUF_SZ;
    if (valid && flen > 0) {
        usize copy = flen;
        if (copy > max_len) copy = max_len;
        memcpy(out, g_rx_bufs[idx], copy);
        flen = (u16)copy;
    } else {
        flen = 0;
    }
    d->status = 0;
    d->errors = 0;
    __asm__ volatile("mfence" ::: "memory");
    g_rx_cur = (idx + 1) % E1000_NUM_RX;
    w32(E1000_RDT, idx);
    if (valid) g_rx_pkts++;
    spin_unlock_irqrestore(&g_rx_lock, flags);
    return (i64)flen;
}
