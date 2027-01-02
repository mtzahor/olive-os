#include "i2c_hid.h"
#include "hid_parse.h"
#include "pointer.h"
#include "pci/pci.h"
#include "mm/vmm.h"
#include "time/timer.h"
#include "sched/thread.h"
#include "sched/sched.h"
#include "console/kprintf.h"
#include "lib/string.h"

/*
 * Intel LPSS DesignWare I2C-HID Touchpad Driver (Alder Lake-N / Twin Lake N150).
 * - Transitions LPSS PCI functions into D0 via PCI Power Management capability.
 * - Dynamically assigns 64-bit BAR0 when left unassigned by UEFI (as seen on
 *   ASUS Vivobook N150 where 00:15.0 / 00:19.0 arrive with BAR0 == 0).
 * - Performs full Linux intel_lpss_init_dev() sequence (reset cycle + REMAP_ADDR).
 * - Validates DW_IC_COMP_TYPE (0xFC == 0x44570140); retries gap BAR0 on 0xFFFFFFFF.
 * - Configures 133 MHz LPSS Standard Mode (100 kHz) and falls back to Fast Mode (400 kHz).
 * - Uses pipelined multi-byte DesignWare FIFO reads (no premature STOP).
 * - Scans 7-bit addresses 0x08..0x77 plus direct descriptor probes on common touchpad
 *   addresses, parses dual-collection (PTP + Mouse) Report Descriptors, activates
 *   Precision Touchpad Input Mode (Feature SET_REPORT 0x03), and handles 256B reports.
 */

/* DesignWare I2C register offsets */
#define DW_IC_CON            0x00
#define DW_IC_TAR            0x04
#define DW_IC_DATA_CMD       0x10
#define DW_IC_SS_SCL_HCNT    0x14
#define DW_IC_SS_SCL_LCNT    0x18
#define DW_IC_FS_SCL_HCNT    0x1C
#define DW_IC_FS_SCL_LCNT    0x20
#define DW_IC_INTR_MASK      0x30
#define DW_IC_RAW_INTR_STAT  0x34
#define DW_IC_CLR_INTR       0x40
#define DW_IC_CLR_TX_ABRT    0x54
#define DW_IC_ENABLE         0x6C
#define DW_IC_STATUS         0x70
#define DW_IC_TXFLR          0x74
#define DW_IC_RXFLR          0x78
#define DW_IC_SDA_HOLD       0x7C
#define DW_IC_TX_ABRT_SOURCE 0x80
#define DW_IC_ENABLE_STATUS  0x9C
#define DW_IC_COMP_TYPE      0xFC

#define DW_COMP_TYPE_VALUE   0x44570140U
#define LPSS_RESETS          0x204
#define LPSS_PRIV_REMAP_ADDR 0x240

#define MAX_I2C_DEVS         6
#define MAX_RDESC_BUF        2048

typedef struct {
    bool active;
    u8   bus, dev, func;
    u16  addr;
    u16  hid_desc_reg;
    u16  report_desc_reg;
    u16  report_desc_len;
    u16  input_reg;
    u16  cmd_reg;
    u16  data_reg;
    u16  max_input_len;
    u16  vid;
    u16  pid;
    u8   read_fail_streak;
    bool use_reg_read;
    volatile u8 *mmio;
    HidPointerState ptr;
} I2cHidDev;

static I2cHidDev g_devs[MAX_I2C_DEVS];
static u32 g_dev_count = 0;
static u32 g_ctrl_count = 0;
static u32 g_cand_count = 0;
static u32 g_ack_total = 0;
static u8  g_rdesc_scratch[MAX_RDESC_BUF];
static u8  g_rx_scratch[256];
static char g_ctrl_summary[64];

static inline u32 r32(volatile u8 *b, u32 off) { return *(volatile u32 *)(b + off); }
static inline void w32(volatile u8 *b, u32 off, u32 v) { *(volatile u32 *)(b + off) = v; }

static usize s_str(char *b, usize p, usize c, const char *s) {
    while (*s && p + 1 < c) b[p++] = *s++;
    return p;
}

static usize s_u64(char *b, usize p, usize c, u64 v) {
    char t[24]; int n = 0;
    if (v == 0) t[n++] = '0';
    else while (v > 0) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && p + 1 < c) b[p++] = t[--n];
    return p;
}

static usize s_hex(char *b, usize p, usize c, u64 v, int w) {
    static const char h[] = "0123456789abcdef";
    for (int i = w - 1; i >= 0 && p + 1 < c; i--) b[p++] = h[(v >> (i * 4)) & 0xF];
    return p;
}

static bool dw_enable(volatile u8 *mmio, bool on) {
    if (!on) {
        u64 idle_dl = timer_now_ns() + 5000000ULL;
        while ((r32(mmio, DW_IC_STATUS) & 1U) && timer_now_ns() < idle_dl) {
            timer_busy_wait_us(20);
        }
    }
    w32(mmio, DW_IC_ENABLE, on ? 1U : 0U);
    for (int i = 0; i < 300; i++) {
        u32 st = r32(mmio, DW_IC_ENABLE_STATUS) & 1U;
        if (st == (on ? 1U : 0U)) return true;
        timer_busy_wait_us(20);
    }
    return false;
}

static void dw_drain_rx(volatile u8 *mmio) {
    for (int i = 0; i < 64 && (r32(mmio, DW_IC_STATUS) & (1U << 3)); i++) {
        (void)r32(mmio, DW_IC_DATA_CMD);
    }
}

static void lpss_hw_reset_and_remap(volatile u8 *mmio, u64 bar0) {
    /* Linux intel_lpss_init_dev(): assert reset, deassert FUNC+IDMA, program REMAP_ADDR */
    w32(mmio, LPSS_RESETS, 0);
    timer_busy_wait_us(1000);
    w32(mmio, LPSS_RESETS, 0x07U);
    timer_busy_wait_us(2000);
    w32(mmio, LPSS_PRIV_REMAP_ADDR, (u32)(bar0 & 0xFFFFFFFFULL));
    w32(mmio, LPSS_PRIV_REMAP_ADDR + 4, (u32)(bar0 >> 32));
}

static void dw_i2c_set_mode(volatile u8 *mmio, bool fast_mode) {
    (void)dw_enable(mmio, false);
    w32(mmio, DW_IC_INTR_MASK, 0);
    (void)r32(mmio, DW_IC_CLR_INTR);
    (void)r32(mmio, DW_IC_CLR_TX_ABRT);
    dw_drain_rx(mmio);

    /* Alder Lake-N / Twin Lake LPSS I2C input clock is 133 MHz (bxt_i2c_info).
     * Preserve valid UEFI Standard-Mode SCL timings if present; else ~100 kHz. */
    u32 ss_h = r32(mmio, DW_IC_SS_SCL_HCNT);
    u32 ss_l = r32(mmio, DW_IC_SS_SCL_LCNT);
    u32 fs_h = r32(mmio, DW_IC_FS_SCL_HCNT);
    u32 fs_l = r32(mmio, DW_IC_FS_SCL_LCNT);
    u32 sda_hold = r32(mmio, DW_IC_SDA_HOLD);

    if (ss_h < 20 || ss_h > 4000 || ss_l < 20 || ss_l > 4000) {
        w32(mmio, DW_IC_SS_SCL_HCNT, 600);
        w32(mmio, DW_IC_SS_SCL_LCNT, 730);
    }
    if (fs_h < 10 || fs_h > 1000 || fs_l < 10 || fs_l > 1000) {
        w32(mmio, DW_IC_FS_SCL_HCNT, 115);
        w32(mmio, DW_IC_FS_SCL_LCNT, 215);
    }
    if (sda_hold == 0 || sda_hold == 0xFFFFFFFFU) {
        w32(mmio, DW_IC_SDA_HOLD, 40);
    }

    /* Master, speed (1=SS 100kHz, 2=FS 400kHz), 7-bit addr, RESTART_EN, SLAVE_DISABLE */
    u32 speed_bits = fast_mode ? (2U << 1) : (1U << 1);
    w32(mmio, DW_IC_CON, (1U << 0) | speed_bits | (1U << 5) | (1U << 6));
}

/* Pipelined DesignWare I2C master transfer (safe for arbitrarily long multi-byte reads) */
static bool dw_i2c_xfer(volatile u8 *mmio, u16 addr,
                        const u8 *tx, usize tx_len,
                        u8 *rx, usize rx_len) {
    if (!dw_enable(mmio, false)) return false;
    (void)r32(mmio, DW_IC_CLR_INTR);
    (void)r32(mmio, DW_IC_CLR_TX_ABRT);
    dw_drain_rx(mmio);
    w32(mmio, DW_IC_TAR, (u32)(addr & 0x7FU));
    if (!dw_enable(mmio, true)) return false;

    /* 1. Send TX bytes */
    for (usize i = 0; i < tx_len; i++) {
        u64 dl = timer_now_ns() + 12000000ULL;
        while (!(r32(mmio, DW_IC_STATUS) & (1U << 1))) { /* TFNF */
            if (r32(mmio, DW_IC_RAW_INTR_STAT) & (1U << 6)) goto fail;
            if (timer_now_ns() > dl) goto fail;
        }
        u32 cmd = (u32)tx[i];
        if (rx_len == 0 && i + 1 == tx_len) cmd |= (1U << 9); /* STOP */
        w32(mmio, DW_IC_DATA_CMD, cmd);
    }

    /* 2. Pipelined RX reads (keep up to 14 bytes in flight to prevent TX FIFO underrun/STOP) */
    usize sent = 0;
    usize got = 0;
    u64 dl = timer_now_ns() + 40000000ULL + (u64)rx_len * 400000ULL;
    while (got < rx_len) {
        if (r32(mmio, DW_IC_RAW_INTR_STAT) & (1U << 6)) goto fail;
        if (timer_now_ns() > dl) goto fail;

        while (sent < rx_len && (sent - got) < 14 && (r32(mmio, DW_IC_STATUS) & (1U << 1))) {
            u32 cmd = (1U << 8); /* READ */
            if (sent == 0 && tx_len > 0) cmd |= (1U << 10); /* RESTART */
            if (sent + 1 == rx_len) cmd |= (1U << 9);       /* STOP */
            w32(mmio, DW_IC_DATA_CMD, cmd);
            sent++;
        }

        while (got < rx_len && (r32(mmio, DW_IC_STATUS) & (1U << 3))) { /* RFNE */
            rx[got++] = (u8)(r32(mmio, DW_IC_DATA_CMD) & 0xFFU);
        }
    }

    /* 3. Wait for bus idle */
    dl = timer_now_ns() + 12000000ULL;
    while (r32(mmio, DW_IC_STATUS) & (1U << 0)) {
        if (r32(mmio, DW_IC_RAW_INTR_STAT) & (1U << 6)) goto fail;
        if (timer_now_ns() > dl) goto fail;
    }
    if (r32(mmio, DW_IC_RAW_INTR_STAT) & (1U << 6)) goto fail;
    return true;

fail:
    (void)r32(mmio, DW_IC_CLR_TX_ABRT);
    (void)dw_enable(mmio, false);
    return false;
}

static bool hid_send_cmd(I2cHidDev *d, u16 opcode, u8 report_type, u8 report_id) {
    u8 tx[5];
    usize n = 0;
    tx[n++] = (u8)(d->cmd_reg & 0xFF);
    tx[n++] = (u8)(d->cmd_reg >> 8);
    if (report_id < 15) {
        tx[n++] = (u8)(report_id & 0x0F) | (u8)((report_type & 0x03) << 4);
        tx[n++] = (u8)(opcode & 0x0F);
    } else {
        tx[n++] = (u8)(0x0F | ((report_type & 0x03) << 4));
        tx[n++] = (u8)(opcode & 0x0F);
        tx[n++] = report_id;
    }
    return dw_i2c_xfer(d->mmio, d->addr, tx, n, NULL, 0);
}

static bool hid_set_ptp_input_mode(I2cHidDev *d, u8 report_id, u8 mode_len) {
    /*
     * I2C-HID SET_REPORT (Feature = 0x03, opcode = 0x03) with Precision Touchpad
     * Input Mode = 0x03 (Windows Precision Touchpad multitouch surface).
     * Handles variable report length (1..4 bytes, zero-padded) and extended
     * report_id >= 15 per I2C-HID v1.0 specification.
     */
    if (mode_len < 1) mode_len = 1;
    if (mode_len > 4) mode_len = 4;
    u16 payload_len = (u16)(2 + 1 + mode_len); /* len_lo/hi + report_id + data[mode_len] */

    u8 tx[16];
    usize n = 0;
    tx[n++] = (u8)(d->cmd_reg & 0xFF);
    tx[n++] = (u8)(d->cmd_reg >> 8);
    if (report_id < 15) {
        tx[n++] = (u8)((report_id & 0x0F) | (0x03U << 4));
        tx[n++] = 0x03; /* SET_REPORT */
    } else {
        tx[n++] = (u8)(0x0F | (0x03U << 4));
        tx[n++] = 0x03; /* SET_REPORT */
        tx[n++] = report_id;
    }
    tx[n++] = (u8)(d->data_reg & 0xFF);
    tx[n++] = (u8)(d->data_reg >> 8);
    tx[n++] = (u8)(payload_len & 0xFF);
    tx[n++] = (u8)(payload_len >> 8);
    tx[n++] = report_id;
    tx[n++] = 0x03; /* Mode 3: Precision Touchpad */
    for (u8 i = 1; i < mode_len; i++) tx[n++] = 0x00;
    return dw_i2c_xfer(d->mmio, d->addr, tx, n, NULL, 0);
}

static bool try_bind_hid_desc(const PciDevice *pci, volatile u8 *mmio, u16 addr,
                              const u16 *regs, usize reg_count, bool retry_once) {
    for (usize ri = 0; ri < reg_count; ri++) {
        u8 tx[2] = { (u8)(regs[ri] & 0xFF), (u8)(regs[ri] >> 8) };
        u8 desc[30];
        bool got = false;
        for (int attempt = 0; attempt < (retry_once ? 2 : 1); attempt++) {
            memset(desc, 0, sizeof(desc));
            if (dw_i2c_xfer(mmio, addr, tx, 2, desc, 30)) {
                got = true;
                break;
            }
            if (retry_once && attempt == 0) timer_busy_wait_us(5000);
        }
        if (!got) continue;

        u16 dlen = (u16)desc[0] | ((u16)desc[1] << 8);
        u16 bcd  = (u16)desc[2] | ((u16)desc[3] << 8);
        if (dlen != 30 || bcd != 0x0100) continue;
        if (g_dev_count >= MAX_I2C_DEVS) return false;

        I2cHidDev *d = &g_devs[g_dev_count];
        memset(d, 0, sizeof(*d));
        d->active = true;
        d->bus = pci->bus;
        d->dev = pci->dev;
        d->func = pci->func;
        d->addr = addr;
        d->hid_desc_reg    = regs[ri];
        d->report_desc_len = (u16)desc[4]  | ((u16)desc[5]  << 8);
        d->report_desc_reg = (u16)desc[6]  | ((u16)desc[7]  << 8);
        d->max_input_len   = (u16)desc[8]  | ((u16)desc[9]  << 8);
        d->input_reg       = (u16)desc[10] | ((u16)desc[11] << 8);
        d->cmd_reg         = (u16)desc[16] | ((u16)desc[17] << 8);
        d->data_reg        = (u16)desc[18] | ((u16)desc[19] << 8);
        d->vid             = (u16)desc[20] | ((u16)desc[21] << 8);
        d->pid             = (u16)desc[22] | ((u16)desc[23] << 8);
        d->mmio = mmio;

        if (d->max_input_len < 5 || d->max_input_len > 256) d->max_input_len = 64;

        /* Power ON + Reset per I2C-HID v1.0 specification */
        hid_send_cmd(d, 0x08, 0, 0); /* SET_POWER(ON) */
        timer_busy_wait_us(10000);
        hid_send_cmd(d, 0x01, 0, 0); /* RESET */
        timer_busy_wait_us(60000);
        u8 sentinel[2];
        (void)dw_i2c_xfer(mmio, addr, NULL, 0, sentinel, 2);

        /* Fetch & parse the actual HID Report Descriptor (supports dual PTP + Mouse) */
        if (d->report_desc_len > 0 && d->report_desc_len <= MAX_RDESC_BUF) {
            u8 rtx[2] = { (u8)(d->report_desc_reg & 0xFF), (u8)(d->report_desc_reg >> 8) };
            memset(g_rdesc_scratch, 0, d->report_desc_len);
            if (dw_i2c_xfer(mmio, addr, rtx, 2, g_rdesc_scratch, d->report_desc_len)) {
                if (hid_parse_descriptor_ex(g_rdesc_scratch, d->report_desc_len,
                                            &d->ptr.layout, &d->ptr.alt_layout)) {
                    d->ptr.has_alt = d->ptr.alt_layout.valid;
                    if (d->ptr.layout.input_mode_report_id > 0) {
                        bool ok = hid_set_ptp_input_mode(d, d->ptr.layout.input_mode_report_id,
                                                         d->ptr.layout.input_mode_len);
                        kprintf("[I2C]  SET_REPORT InputMode=PTP (rid=%u len=%u) -> %s\n",
                                (u32)d->ptr.layout.input_mode_report_id,
                                (u32)d->ptr.layout.input_mode_len, ok ? "ok" : "nack");
                        timer_busy_wait_us(10000);
                    }
                }
            }
        }

        g_dev_count++;
        kprintf("[I2C]  HID touchpad %04x:%04x %02x:%02x.%u addr=0x%02x desc=0x%04x inlen=%u parsed=%u abs=%u rid=%u slots=%u alt=%u\n",
                d->vid, d->pid, d->bus, d->dev, d->func, d->addr, d->hid_desc_reg,
                d->max_input_len, d->ptr.layout.valid ? 1U : 0U,
                d->ptr.layout.is_abs ? 1U : 0U, (u32)d->ptr.layout.report_id,
                (u32)d->ptr.layout.slot_count,
                d->ptr.has_alt ? (u32)d->ptr.alt_layout.report_id : 0U);

        char st[76];
        usize p = 0;
        p = s_hex(st, p, sizeof(st), d->bus, 2);
        p = s_str(st, p, sizeof(st), ":");
        p = s_hex(st, p, sizeof(st), d->dev, 2);
        p = s_str(st, p, sizeof(st), ".");
        p = s_hex(st, p, sizeof(st), d->func, 1);
        p = s_str(st, p, sizeof(st), "@0x");
        p = s_hex(st, p, sizeof(st), d->addr, 2);
        p = s_str(st, p, sizeof(st), " ");
        p = s_hex(st, p, sizeof(st), d->vid, 4);
        p = s_str(st, p, sizeof(st), ":");
        p = s_hex(st, p, sizeof(st), d->pid, 4);
        if (d->ptr.layout.is_touchpad && d->ptr.has_alt) {
            p = s_str(st, p, sizeof(st), " PTP+Mouse");
        } else if (d->ptr.layout.is_touchpad) {
            p = s_str(st, p, sizeof(st), " PTP active");
        } else if (d->ptr.layout.valid) {
            p = s_str(st, p, sizeof(st), " HID pointer");
        } else {
            p = s_str(st, p, sizeof(st), " HID fallback");
        }
        st[p] = 0;
        input_set_source_status("I2C-HID", st);
        return true;
    }
    return false;
}

static bool scan_ctrl(const PciDevice *pci, volatile u8 *mmio, bool fast_mode) {
    static const u16 all_regs[] = {
        0x0001, 0x0020, 0x0000, 0x0002, 0x0010,
        0x0021, 0x0030, 0x0040, 0x0100, 0x2000
    };
    static const u16 prio_addrs[] = {
        0x15, 0x2c, 0x38, 0x10, 0x20, 0x2a, 0x2b, 0x2d, 0x4c, 0x5d
    };
    static const u16 prio_regs[] = { 0x0001, 0x0020 };

    bool acked[128];
    memset(acked, 0, sizeof(acked));
    bool found = false;

    dw_i2c_set_mode(mmio, fast_mode);

    for (u16 addr = 0x08; addr <= 0x77; addr++) {
        u8 ping = 0;
        if (!dw_i2c_xfer(mmio, addr, NULL, 0, &ping, 1)) continue;
        acked[addr] = true;
        g_ack_total++;
        kprintf("[I2C]  %02x:%02x.%u (%s) ACK at addr=0x%02x\n",
                pci->bus, pci->dev, pci->func, fast_mode ? "400k" : "100k", addr);
        if (try_bind_hid_desc(pci, mmio, addr, all_regs, sizeof(all_regs) / sizeof(all_regs[0]), false)) {
            found = true;
        }
    }

    /* Direct descriptor probes for priority touchpad addresses that NACK bare 1-byte reads */
    for (usize i = 0; i < sizeof(prio_addrs) / sizeof(prio_addrs[0]); i++) {
        u16 addr = prio_addrs[i];
        if (acked[addr]) continue;
        if (try_bind_hid_desc(pci, mmio, addr, prio_regs, sizeof(prio_regs) / sizeof(prio_regs[0]), true)) {
            found = true;
        }
    }

    return found;
}

static void poll_one_dev(I2cHidDev *d) {
    usize want = d->max_input_len;
    if (want > sizeof(g_rx_scratch)) want = sizeof(g_rx_scratch);

    for (int burst = 0; burst < 4; burst++) {
        bool ok;
        if (!d->use_reg_read) {
            ok = dw_i2c_xfer(d->mmio, d->addr, NULL, 0, g_rx_scratch, want);
        } else {
            u8 tx[2] = { (u8)(d->input_reg & 0xFF), (u8)(d->input_reg >> 8) };
            ok = dw_i2c_xfer(d->mmio, d->addr, tx, 2, g_rx_scratch, want);
        }
        if (!ok) {
            if (d->read_fail_streak < 10) d->read_fail_streak++;
            if (d->read_fail_streak == 2) d->use_reg_read = !d->use_reg_read;
            return;
        }
        d->read_fail_streak = 0;

        u16 rlen = (u16)g_rx_scratch[0] | ((u16)g_rx_scratch[1] << 8);
        if (rlen == 0 || rlen == 0xFFFF || rlen < 5 || rlen > want) return;

        const u8 *rep = g_rx_scratch + 2;
        usize payload = (usize)(rlen - 2);

        if (d->ptr.layout.valid || d->ptr.has_alt) {
            hid_process_pointer_report(&d->ptr, rep, payload);
            if (!hid_state_needs_more_packets(&d->ptr)) return;
            continue;
        }

        /* Fallback heuristic if report descriptor fetch failed */
        if (payload == 3 || payload == 4) {
            u8 off = (payload == 4 && rep[0] != 0) ? 1 : 0;
            u8 btns = rep[off] & 0x07U;
            i32 dx = (i32)(i8)rep[off + 1];
            i32 dy = (i32)(i8)rep[off + 2];
            u32 ob = 0;
            if (btns & 1U) ob |= OLIVE_BTN_LEFT;
            if (btns & 2U) ob |= OLIVE_BTN_RIGHT;
            if (btns & 4U) ob |= OLIVE_BTN_MIDDLE;
            input_push_rel(dx, dy, 0, ob);
        }
        return;
    }
}

void i2c_hid_poll_once(void) {
    for (u32 i = 0; i < g_dev_count; i++) {
        if (g_devs[i].active) poll_one_dev(&g_devs[i]);
    }
}

static void i2c_hid_poll_thread(void *arg) {
    (void)arg;
    for (;;) {
        i2c_hid_poll_once();
        sched_sleep_ms(4);
    }
}

static bool is_excluded_serialbus(const PciDevice *d) {
    /* Exclude Intel SPI Flash (00:1f.5 0x54a4) and GSPI (00:12.6 0x54fb) */
    if (d->dev == 0x1F && d->func == 5) return true;
    if (d->device_id == 0x54A4 || d->device_id == 0x54FB) return true;
    return false;
}

void i2c_hid_init(void) {
    memset(g_devs, 0, sizeof(g_devs));
    g_dev_count = 0;
    g_ctrl_count = 0;
    g_cand_count = 0;
    g_ack_total = 0;
    g_ctrl_summary[0] = 0;
    usize sum_pos = 0;

    u32 n = pci_device_count();
    for (u32 i = 0; i < n && g_ctrl_count < MAX_I2C_DEVS; i++) {
        const PciDevice *d = pci_device(i);
        if (!d || d->vendor_id != 0x8086 || d->class_code != 0x0C || d->subclass != 0x80) {
            continue;
        }
        if (is_excluded_serialbus(d)) continue;
        g_cand_count++;

        u16 orig_cmd = pci_cfg_read16(d->bus, d->dev, d->func, 0x04);
        bool assigned = false;
        u64 bar0 = d->bar[0];
        if (bar0 == 0) {
            bar0 = pci_assign_bar0(d, false);
            assigned = (bar0 != 0);
        } else {
            pci_set_power_d0(d);
        }
        if (bar0 == 0) {
            if (sum_pos > 0) sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), " ");
            sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->dev, 2);
            sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ".");
            sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->func, 1);
            sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ":nobar");
            g_ctrl_summary[sum_pos] = 0;
            kprintf("[I2C]  %02x:%02x.%u (%04x:%04x) BAR0 unavailable (skipping)\n",
                    d->bus, d->dev, d->func, d->vendor_id, d->device_id);
            continue;
        }

        pci_enable_mmio_busmaster(d);
        pci_disable_intx(d);
        volatile u8 *mmio = (volatile u8 *)vmm_map_mmio(bar0, 0x1000);
        if (!mmio) {
            if (assigned) pci_clear_bar0(d, orig_cmd);
            continue;
        }

        /* Read-before-write safety: abort cleanly if MMIO does not decode to this device */
        u32 pre_rst = r32(mmio, LPSS_RESETS);
        u32 pre_comp = r32(mmio, DW_IC_COMP_TYPE);
        if (pre_rst == 0xFFFFFFFFU && pre_comp == 0xFFFFFFFFU) {
            if (assigned) pci_clear_bar0(d, orig_cmd);
            if (sum_pos > 0) sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), " ");
            sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->dev, 2);
            sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ".");
            sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->func, 1);
            sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ":no-decode");
            g_ctrl_summary[sum_pos] = 0;
            kprintf("[I2C]  %02x:%02x.%u (%04x:%04x) bar=0x%lx not decoding (0xFFFFFFFF)\n",
                    d->bus, d->dev, d->func, d->vendor_id, d->device_id, bar0);
            continue;
        }

        lpss_hw_reset_and_remap(mmio, bar0);
        u32 comp = r32(mmio, DW_IC_COMP_TYPE);
        if (comp != DW_COMP_TYPE_VALUE) {
            if (assigned) pci_clear_bar0(d, orig_cmd);
            if (sum_pos > 0) sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), " ");
            sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->dev, 2);
            sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ".");
            sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->func, 1);
            sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ":comp=");
            sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), comp, 8);
            g_ctrl_summary[sum_pos] = 0;
            kprintf("[I2C]  %02x:%02x.%u (%04x:%04x) bar=0x%lx unexpected COMP_TYPE=0x%08x (skipping)\n",
                    d->bus, d->dev, d->func, d->vendor_id, d->device_id, bar0, comp);
            continue;
        }

        g_ctrl_count++;
        if (sum_pos > 0) sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), " ");
        sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->dev, 2);
        sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ".");
        sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), d->func, 1);
        sum_pos = s_str(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), ":0x");
        sum_pos = s_hex(g_ctrl_summary, sum_pos, sizeof(g_ctrl_summary), bar0,
                        bar0 > 0xFFFFFFFFULL ? 10 : 8);
        g_ctrl_summary[sum_pos] = 0;

        kprintf("[I2C]  LPSS ctrl %02x:%02x.%u (%04x:%04x) ready bar=0x%lx comp=0x%08x\n",
                d->bus, d->dev, d->func, d->vendor_id, d->device_id, bar0, comp);

        /* Scan Standard Mode (100 kHz), fall back to Fast Mode (400 kHz) if no HID found */
        if (!scan_ctrl(d, mmio, false)) {
            (void)scan_ctrl(d, mmio, true);
        }
    }

    if (g_cand_count == 0) {
        kprintf("[I2C]  No Intel LPSS I2C controllers present\n");
    } else if (g_dev_count == 0) {
        kprintf("[I2C]  Scanned %u/%u LPSS I2C controller(s) (%s, acks=%u); no I2C-HID touchpad detected\n",
                g_ctrl_count, g_cand_count, g_ctrl_summary, g_ack_total);
        char msg[76];
        usize p = 0;
        p = s_u64(msg, p, sizeof(msg), g_ctrl_count);
        p = s_str(msg, p, sizeof(msg), "/");
        p = s_u64(msg, p, sizeof(msg), g_cand_count);
        p = s_str(msg, p, sizeof(msg), " (");
        p = s_str(msg, p, sizeof(msg), g_ctrl_summary);
        p = s_str(msg, p, sizeof(msg), ") acks=");
        p = s_u64(msg, p, sizeof(msg), g_ack_total);
        msg[p] = 0;
        input_set_source_status("I2C-HID", msg);
    }
}

void i2c_hid_start_poll_thread(void) {
    if (g_dev_count == 0) return;
    thread_create_kernel("i2c-hid-poll", i2c_hid_poll_thread, NULL);
}

bool i2c_hid_present(void) {
    return g_dev_count > 0;
}
