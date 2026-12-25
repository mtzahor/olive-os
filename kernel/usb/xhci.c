#include "xhci.h"
#include "pci/pci.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "time/timer.h"
#include "input/kbd.h"
#include "input/hid_parse.h"
#include "input/pointer.h"
#include "sched/thread.h"
#include "sched/sched.h"
#include "console/kprintf.h"
#include "lib/string.h"

/* xHCI Capability Registers (MMIO offsets) */
#define XHCI_CAP_CAPLENGTH   0x00
#define XHCI_CAP_HCIVERSION  0x02
#define XHCI_CAP_HCSPARAMS1  0x04
#define XHCI_CAP_HCSPARAMS2  0x08
#define XHCI_CAP_HCCPARAMS1  0x10
#define XHCI_CAP_DBOFF       0x14
#define XHCI_CAP_RTSOFF      0x18

/* xHCI Operational Registers (relative to op_base) */
#define XHCI_OP_USBCMD   0x00
#define XHCI_OP_USBSTS   0x04
#define XHCI_OP_CRCR     0x18
#define XHCI_OP_DCBAAP   0x30
#define XHCI_OP_CONFIG   0x38
#define XHCI_OP_PORTSC   0x400

/* TRB types */
#define TRB_NORMAL             1
#define TRB_SETUP              2
#define TRB_DATA               3
#define TRB_STATUS             4
#define TRB_LINK               6
#define TRB_ENABLE_SLOT        9
#define TRB_DISABLE_SLOT       10
#define TRB_ADDRESS_DEVICE     11
#define TRB_CONFIG_EP          12
#define TRB_EVAL_CTX           13
#define TRB_RESET_EP           14
#define TRB_SET_TR_DEQ         16
#define TRB_TRANSFER_EVENT     32
#define TRB_CMD_COMPLETE       33
#define TRB_PORT_STATUS_CHANGE 34

#define RING_TRBS       64
#define MAX_XHCI_CTRLS  4
#define MAX_HID_DEVS    12
#define MAX_ROOT_PORTS  32
#define MAX_CFG_BUF     2048

typedef struct {
    u64 param;
    u32 status;
    u32 control;
} PACKED XhciTrb;

typedef struct {
    u64 ring_base;
    u32 ring_size;
    u32 reserved;
} PACKED XhciErstEntry;

typedef struct {
    bool active;
    bool is_mouse;
    u8   protocol;
    u8   prev_buttons;
    u8   ctrl_idx;
    u8   slot_id;
    u8   root_port;
    u32  route;
    u8   speed;
    u8   ep_id;       /* DCI (2 * ep_num + 1 for IN) */
    u8   ep_num;
    u8   iface_num;
    u16  max_pkt;
    u16  vid;
    u16  pid;
    XhciTrb *int_ring;
    u64  int_ring_phys;
    u32  int_enq;
    u8   int_cycle;
    u8  *report_buf;
    u64  report_phys;
    u64  dev_ctx_phys;
    HidPointerState ptr;
} HidDev;

typedef struct {
    bool present;
    u8   index;
    u8   bus, dev, func;
    u16  vendor, device;
    u16  hci_ver;
    u8   max_slots;
    u8   max_ports;
    u32  scratchpads;
    usize ctx_size;

    volatile u8  *cap;
    volatile u8  *op;
    volatile u8  *rt;
    volatile u32 *db;

    u64 *dcbaa;
    u64  dcbaa_phys;

    XhciTrb *cmd_ring;
    u64  cmd_phys;
    u32  cmd_enq;
    u8   cmd_cycle;

    XhciTrb *evt_ring;
    u64  evt_phys;
    u32  evt_deq;
    u8   evt_cycle;
    u64  erst_phys;

    bool port_probed[MAX_ROOT_PORTS];
    u32  hub_count;
    HidDev devs[MAX_HID_DEVS];
    u32  dev_count;
    u32  kbd_count;
    u32  mouse_count;
} XhciCtrl;

static XhciCtrl g_ctrls[MAX_XHCI_CTRLS];
static u32 g_ctrl_count = 0;

static inline u32 mmio_r32(volatile u8 *b, u32 off) { return *(volatile u32 *)(b + off); }
static inline void mmio_w32(volatile u8 *b, u32 off, u32 v) { *(volatile u32 *)(b + off) = v; }
static inline void mmio_w64(volatile u8 *b, u32 off, u64 v) {
    mmio_w32(b, off, (u32)v);
    mmio_w32(b, off + 4, (u32)(v >> 32));
}

static void ring_doorbell(XhciCtrl *c, u8 slot, u8 target) {
    c->db[slot] = (u32)target;
}

static void cmd_push(XhciCtrl *c, u64 param, u32 status, u32 ctrl) {
    XhciTrb *t = &c->cmd_ring[c->cmd_enq];
    t->param = param;
    t->status = status;
    t->control = (ctrl & ~1U) | c->cmd_cycle;
    c->cmd_enq++;
    if (c->cmd_enq == RING_TRBS - 1) {
        XhciTrb *link = &c->cmd_ring[RING_TRBS - 1];
        link->param = c->cmd_phys;
        link->status = 0;
        link->control = (TRB_LINK << 10) | (1U << 1) /* TC */ | c->cmd_cycle;
        c->cmd_enq = 0;
        c->cmd_cycle ^= 1;
    }
    __asm__ volatile("mfence" ::: "memory");
    ring_doorbell(c, 0, 0);
}

static bool poll_event(XhciCtrl *c, XhciTrb *out) {
    XhciTrb *e = &c->evt_ring[c->evt_deq];
    if ((e->control & 1U) != c->evt_cycle) return false;
    *out = *e;
    c->evt_deq++;
    if (c->evt_deq == RING_TRBS) {
        c->evt_deq = 0;
        c->evt_cycle ^= 1;
    }
    /* Update ERDP (Interrupter 0 at rt + 0x20, ERDP at +0x18), clear EHB (bit 3) */
    u64 new_erdp = c->evt_phys + (u64)c->evt_deq * sizeof(XhciTrb);
    mmio_w64(c->rt, 0x20 + 0x18, new_erdp | (1ULL << 3));
    return true;
}

static void handle_transfer_event(XhciCtrl *c, const XhciTrb *ev) {
    u8 slot = (u8)((ev->control >> 24) & 0xFF);
    u8 dci  = (u8)((ev->control >> 16) & 0x1F);
    u8 cc   = (u8)((ev->status >> 24) & 0xFF);

    for (u32 i = 0; i < c->dev_count; i++) {
        HidDev *k = &c->devs[i];
        if (!k->active || k->slot_id != slot || k->ep_id != dci) continue;
        if (cc == 1 || cc == 13) { /* Success or Short Packet */
            u32 rem = ev->status & 0xFFFFFFU;
            u32 got = (k->max_pkt >= rem) ? (k->max_pkt - rem) : 0;
            if (k->is_mouse) {
                if (k->ptr.layout.valid && k->protocol == 0) {
                    hid_process_pointer_report(&k->ptr, k->report_buf, got);
                } else if (got >= 3) {
                    u8 btns = k->report_buf[0] & 0x07U;
                    i32 dx = (i32)(i8)k->report_buf[1];
                    i32 dy = (i32)(i8)k->report_buf[2];
                    i32 wheel = (got >= 4) ? (i32)(i8)k->report_buf[3] : 0;
                    u32 ob = 0;
                    if (btns & 1U) ob |= OLIVE_BTN_LEFT;
                    if (btns & 2U) ob |= OLIVE_BTN_RIGHT;
                    if (btns & 4U) ob |= OLIVE_BTN_MIDDLE;
                    k->prev_buttons = btns;
                    input_push_rel(dx, dy, wheel, ob);
                }
            } else {
                kbd_hid_report(k->report_buf);
            }
            memset(k->report_buf, 0, k->max_pkt);
        }
        /* Re-arm Interrupt IN Normal TRB */
        XhciTrb *t = &k->int_ring[k->int_enq];
        t->param = k->report_phys;
        t->status = k->max_pkt;
        t->control = (TRB_NORMAL << 10) | (1U << 5) /* IOC */ | k->int_cycle;
        k->int_enq++;
        if (k->int_enq == RING_TRBS - 1) {
            XhciTrb *link = &k->int_ring[RING_TRBS - 1];
            link->param = k->int_ring_phys;
            link->status = 0;
            link->control = (TRB_LINK << 10) | (1U << 1) | k->int_cycle;
            k->int_enq = 0;
            k->int_cycle ^= 1;
        }
        __asm__ volatile("mfence" ::: "memory");
        ring_doorbell(c, k->slot_id, k->ep_id);
        return;
    }
}

static bool wait_event(XhciCtrl *c, u32 wanted_type, u8 wanted_slot, XhciTrb *out, u32 timeout_ms) {
    u64 deadline = timer_now_ns() + (u64)timeout_ms * 1000000ULL;
    while (timer_now_ns() < deadline) {
        XhciTrb ev;
        if (poll_event(c, &ev)) {
            u32 type = (ev.control >> 10) & 0x3F;
            u8 slot = (u8)((ev.control >> 24) & 0xFF);
            if (type == wanted_type && (wanted_slot == 0 || slot == wanted_slot)) {
                *out = ev;
                return true;
            }
            if (type == TRB_TRANSFER_EVENT) {
                handle_transfer_event(c, &ev);
            }
        } else {
            timer_busy_wait_us(100);
        }
    }
    return false;
}

static bool cmd_exec(XhciCtrl *c, u64 param, u32 status, u32 type, u8 slot, u8 dci, XhciTrb *out) {
    u32 ctrl = (type << 10) | ((u32)dci << 16) | ((u32)slot << 24);
    cmd_push(c, param, status, ctrl);
    if (!wait_event(c, TRB_CMD_COMPLETE, 0, out, 500)) return false;
    u8 cc = (u8)((out->status >> 24) & 0xFF);
    return cc == 1;
}

static void ep0_push(XhciTrb *ring, u64 ring_phys, u32 *enq, u8 *cyc, u64 p, u32 s, u32 c) {
    XhciTrb *t = &ring[*enq];
    t->param = p;
    t->status = s;
    t->control = (c & ~1U) | *cyc;
    (*enq)++;
    if (*enq == RING_TRBS - 1) {
        XhciTrb *link = &ring[RING_TRBS - 1];
        link->param = ring_phys;
        link->status = 0;
        link->control = (TRB_LINK << 10) | (1U << 1) | *cyc;
        *enq = 0;
        *cyc ^= 1;
    }
}

static bool ep0_control(XhciCtrl *c, u8 slot, XhciTrb *ring, u64 ring_phys, u32 *enq, u8 *cyc,
                        u8 req_type, u8 req, u16 val, u16 idx, u16 len, u64 data_phys) {
    u64 setup = (u64)req_type | ((u64)req << 8) | ((u64)val << 16) |
                ((u64)idx << 32) | ((u64)len << 48);
    u32 trt = (len == 0) ? 0 : ((req_type & 0x80) ? 3U : 2U);
    ep0_push(ring, ring_phys, enq, cyc, setup, 8,
             (TRB_SETUP << 10) | (1U << 6) /* IDT */ | (trt << 16));
    if (len > 0) {
        u32 dir = (req_type & 0x80) ? (1U << 16) : 0;
        ep0_push(ring, ring_phys, enq, cyc, data_phys, len, (TRB_DATA << 10) | dir);
    }
    u32 sdir = (len > 0 && (req_type & 0x80)) ? 0 : (1U << 16);
    ep0_push(ring, ring_phys, enq, cyc, 0, 0,
             (TRB_STATUS << 10) | sdir | (1U << 5) /* IOC */);
    __asm__ volatile("mfence" ::: "memory");
    ring_doorbell(c, slot, 1);

    XhciTrb ev;
    if (!wait_event(c, TRB_TRANSFER_EVENT, slot, &ev, 500)) return false;
    u8 cc = (u8)((ev.status >> 24) & 0xFF);
    if (cc == 1 || cc == 13) return true;

    /* Recover halted EP0 on STALL (cc == 6) so subsequent transfers succeed */
    if (cc == 6) {
        XhciTrb cev;
        cmd_exec(c, 0, 0, TRB_RESET_EP, slot, 1, &cev);
        u64 deq = (ring_phys + (u64)(*enq) * sizeof(XhciTrb)) | (u64)(*cyc);
        cmd_exec(c, deq, 0, TRB_SET_TR_DEQ, slot, 1, &cev);
    }
    return false;
}

static u32 *ctx_ptr(XhciCtrl *c, u8 *base, usize index) {
    return (u32 *)(base + index * c->ctx_size);
}

static void bios_handoff(XhciCtrl *c) {
    u32 hcc1 = mmio_r32(c->cap, XHCI_CAP_HCCPARAMS1);
    u32 ecp = (hcc1 >> 16) & 0xFFFF;
    if (ecp == 0) return;

    u32 off = ecp << 2;
    for (int i = 0; i < 32 && off < 0x10000; i++) {
        u32 cap = mmio_r32(c->cap, off);
        u8 id = (u8)(cap & 0xFF);
        if (id == 1) { /* USBLEGSUP */
            if (cap & (1U << 16)) { /* BIOS Owned Semaphore */
                mmio_w32(c->cap, off, cap | (1U << 24)); /* Set OS Owned */
                u64 deadline = timer_now_ns() + 1000000000ULL;
                while (timer_now_ns() < deadline) {
                    if (!(mmio_r32(c->cap, off) & (1U << 16))) break;
                    timer_busy_wait_us(1000);
                }
            }
            /* Explicitly disable legacy SMIs in USBLEGCTLSTS (off + 4) */
            u32 ctl = mmio_r32(c->cap, off + 4);
            mmio_w32(c->cap, off + 4, (ctl & 0x000E0000U) | 0xE0000000U);
            return;
        }
        u8 next = (u8)((cap >> 8) & 0xFF);
        if (next == 0) break;
        off += (u32)next << 2;
    }
}

static u16 default_ep0_mps(u8 speed) {
    switch (speed) {
    case 1: return 8;
    case 2: return 8;
    case 3: return 64;
    case 4: return 512;
    default: return 8;
    }
}

static void release_slot(XhciCtrl *c, u8 slot_id, u64 dev_ctx_phys, u64 in_ctx_phys,
                         u64 ep0_phys, u64 buf_phys) {
    XhciTrb ev;
    cmd_exec(c, 0, 0, TRB_DISABLE_SLOT, slot_id, 0, &ev);
    c->dcbaa[slot_id] = 0;
    if (dev_ctx_phys) pmm_free_frame(dev_ctx_phys);
    if (in_ctx_phys)  pmm_free_frame(in_ctx_phys);
    if (ep0_phys)     pmm_free_frame(ep0_phys);
    if (buf_phys)     pmm_free_frame(buf_phys);
}

static void enumerate_device(XhciCtrl *c, u8 root_port, u32 route, u8 speed,
                             u8 tt_hub_slot, u8 tt_port, u8 depth);

static void enumerate_hub(XhciCtrl *c, u8 slot_id, u8 root_port, u32 route, u8 speed,
                          u8 tt_hub_slot, u8 tt_port, u8 depth,
                          XhciTrb *ep0_ring, u64 ep0_phys, u32 *ep0_enq, u8 *ep0_cyc,
                          u64 dev_ctx_phys, u8 *in_ctx, u64 in_ctx_phys,
                          u8 *buf, u64 buf_phys, u8 cfg_val, u16 total_len) {
    /* Find Hub's Interrupt IN endpoint (optional but recommended on Intel xHCI) */
    u8 hub_ep_addr = 0;
    u16 hub_ep_mps = 8;
    for (u16 pos = 0; pos + 2 <= total_len; ) {
        u8 dlen = buf[pos];
        u8 dtype = buf[pos + 1];
        if (dlen < 2 || pos + dlen > total_len) break;
        if (dtype == 5 && dlen >= 7) {
            u8 addr = buf[pos + 2];
            u8 attr = buf[pos + 3];
            if ((addr & 0x80) && ((attr & 0x3) == 3)) {
                hub_ep_addr = addr;
                hub_ep_mps = (u16)buf[pos + 4] | ((u16)buf[pos + 5] << 8);
                break;
            }
        }
        pos += dlen;
    }

    if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                     0x00, 9, cfg_val, 0, 0, 0)) {
        return;
    }

    /* GET_DESCRIPTOR(HUB): 0x29 for USB2, 0x2A for USB3 */
    memset(buf, 0, 16);
    u16 desc_type = (speed == 4) ? 0x2A00 : 0x2900;
    if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                     0xA0, 6, desc_type, 0, 9, buf_phys)) {
        return;
    }
    u8 nbr_ports = buf[2];
    if (nbr_ports == 0 || nbr_ports > 15) return;

    /* Configure Slot Context as a Hub (+ Hub Interrupt IN endpoint if present) */
    u64 hub_int_phys = 0;
    u8 dci = 0;
    memset(in_ctx, 0, PAGE_SIZE);
    u32 add_flags = (1U << 0);
    if (hub_ep_addr != 0) {
        dci = (u8)((hub_ep_addr & 0x0F) * 2 + 1);
        hub_int_phys = pmm_alloc_zero_below(0x100000000ULL);
        if (hub_int_phys) add_flags |= (1U << dci);
        else dci = 0;
    }
    ctx_ptr(c, in_ctx, 0)[1] = add_flags;
    memcpy(ctx_ptr(c, in_ctx, 1), ctx_ptr(c, (u8 *)phys_to_virt(dev_ctx_phys), 0), c->ctx_size);
    u32 *sctx = ctx_ptr(c, in_ctx, 1);
    u32 max_ctx = dci > 0 ? (u32)dci : 1U;
    sctx[0] = (sctx[0] & ~(0x1FU << 27)) | (max_ctx << 27) | (1U << 26); /* Hub bit = 26 */
    sctx[1] = (sctx[1] & 0x00FFFFFFU) | ((u32)nbr_ports << 24);
    if (speed == 3) {
        sctx[2] = (sctx[2] & ~(0x3U << 16)) | (3U << 16); /* TTT = 32 FS bit times */
    }
    if (dci > 0 && hub_int_phys) {
        u32 *ectx = ctx_ptr(c, in_ctx, (usize)dci + 1);
        ectx[0] = (10U << 16); /* interval */
        ectx[1] = (3U << 1) | (7U << 3) /* Interrupt IN */ | ((u32)hub_ep_mps << 16);
        ectx[2] = (u32)(hub_int_phys & 0xFFFFFFF0ULL) | 1U;
        ectx[3] = (u32)(hub_int_phys >> 32);
        ectx[4] = (u32)hub_ep_mps | ((u32)hub_ep_mps << 16);
    }

    XhciTrb ev;
    if (!cmd_exec(c, in_ctx_phys, 0, TRB_CONFIG_EP, slot_id, 0, &ev)) {
        kprintf("[xHCI%u] Hub slot=%u CONFIG_EP failed (cc=%u)\n",
                c->index, slot_id, (u32)((ev.status >> 24) & 0xFF));
        return;
    }

    c->hub_count++;
    kprintf("[xHCI%u] Hub slot=%u (ports=%u speed=%u route=0x%x)\n",
            c->index, slot_id, nbr_ports, speed, route);

    /* Power on all hub ports */
    for (u8 hp = 1; hp <= nbr_ports; hp++) {
        ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                    0x23, 3, 8 /* PORT_POWER */, hp, 0, 0);
    }
    timer_busy_wait_us(100000);

    for (u8 hp = 1; hp <= nbr_ports; hp++) {
        memset(buf, 0, 8);
        if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                         0xA3, 0 /* GET_STATUS */, 0, hp, 4, buf_phys)) {
            continue;
        }
        u16 st = (u16)buf[0] | ((u16)buf[1] << 8);
        if (!(st & 1U)) continue; /* PORT_CONNECTION */

        /* Reset downstream port */
        if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                         0x23, 3 /* SET_FEATURE */, 4 /* PORT_RESET */, hp, 0, 0)) {
            continue;
        }
        bool enabled = false;
        u64 deadline = timer_now_ns() + 100000000ULL;
        while (timer_now_ns() < deadline) {
            timer_busy_wait_us(2000);
            if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                             0xA3, 0, 0, hp, 4, buf_phys)) {
                break;
            }
            st = (u16)buf[0] | ((u16)buf[1] << 8);
            if (!(st & (1U << 4)) && (st & (1U << 1))) {
                enabled = true;
                break;
            }
        }
        /* Clear C_PORT_RESET (20) and C_PORT_CONNECTION (16) */
        ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                    0x23, 1 /* CLEAR_FEATURE */, 20, hp, 0, 0);
        ep0_control(c, slot_id, ep0_ring, ep0_phys, ep0_enq, ep0_cyc,
                    0x23, 1 /* CLEAR_FEATURE */, 16, hp, 0, 0);
        if (!enabled) continue;

        u8 child_speed;
        if (speed == 4)             child_speed = 4;
        else if (st & (1U << 9))    child_speed = 2; /* Low-Speed */
        else if (st & (1U << 10))   child_speed = 3; /* High-Speed */
        else                        child_speed = 1; /* Full-Speed */

        u32 child_route = route | ((u32)(hp & 0xFU) << (depth * 4));
        u8 child_tt_slot = tt_hub_slot;
        u8 child_tt_port = tt_port;
        if (speed == 3 && (child_speed == 1 || child_speed == 2)) {
            child_tt_slot = slot_id;
            child_tt_port = hp;
        }
        enumerate_device(c, root_port, child_route, child_speed,
                         child_tt_slot, child_tt_port, (u8)(depth + 1));
    }
}

static void enumerate_device(XhciCtrl *c, u8 root_port, u32 route, u8 speed,
                             u8 tt_hub_slot, u8 tt_port, u8 depth) {
    if (c->dev_count >= MAX_HID_DEVS) return;

    XhciTrb ev;
    if (!cmd_exec(c, 0, 0, TRB_ENABLE_SLOT, 0, 0, &ev)) return;
    u8 slot_id = (u8)((ev.control >> 24) & 0xFF);
    if (slot_id == 0 || slot_id > c->max_slots) return;

    u64 dev_ctx_phys = pmm_alloc_zero_below(0x100000000ULL);
    u64 in_ctx_phys  = pmm_alloc_zero_below(0x100000000ULL);
    u64 ep0_phys     = pmm_alloc_zero_below(0x100000000ULL);
    u64 buf_phys     = pmm_alloc_zero_below(0x100000000ULL);
    if (!dev_ctx_phys || !in_ctx_phys || !ep0_phys || !buf_phys) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    c->dcbaa[slot_id] = dev_ctx_phys;
    u8 *in_ctx = (u8 *)phys_to_virt(in_ctx_phys);
    XhciTrb *ep0_ring = (XhciTrb *)phys_to_virt(ep0_phys);
    u8 *buf = (u8 *)phys_to_virt(buf_phys);
    u32 ep0_enq = 0;
    u8  ep0_cyc = 1;

    /* Input Control Context: Add Slot (bit 0) + Add EP0 (bit 1) */
    ctx_ptr(c, in_ctx, 0)[1] = (1U << 0) | (1U << 1);
    u32 *slot_ctx = ctx_ptr(c, in_ctx, 1);
    slot_ctx[0] = (route & 0xFFFFFU) | ((u32)speed << 20) | (1U << 27);
    slot_ctx[1] = ((u32)root_port << 16);
    if (tt_hub_slot != 0 && (speed == 1 || speed == 2)) {
        slot_ctx[2] = (u32)tt_hub_slot | ((u32)tt_port << 8);
    }

    u32 *ep0_ctx = ctx_ptr(c, in_ctx, 2);
    ep0_ctx[1] = (3U << 1) | (4U << 3) | ((u32)default_ep0_mps(speed) << 16);
    ep0_ctx[2] = (u32)(ep0_phys & 0xFFFFFFF0ULL) | 1U;
    ep0_ctx[3] = (u32)(ep0_phys >> 32);
    ep0_ctx[4] = 8;

    if (!cmd_exec(c, in_ctx_phys, 0, TRB_ADDRESS_DEVICE, slot_id, 0, &ev)) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    /* Read 8-byte Device Descriptor header to check bMaxPacketSize0 */
    memset(buf, 0, 18);
    if (ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                    0x80, 6, 0x0100, 0, 8, buf_phys)) {
        u16 real_mps = (speed == 4) ? (u16)(1U << buf[7]) : (u16)buf[7];
        if (real_mps >= 8 && real_mps != default_ep0_mps(speed)) {
            memset(in_ctx, 0, PAGE_SIZE);
            ctx_ptr(c, in_ctx, 0)[1] = (1U << 1);
            u32 *e0 = ctx_ptr(c, in_ctx, 2);
            e0[1] = (3U << 1) | (4U << 3) | ((u32)real_mps << 16);
            cmd_exec(c, in_ctx_phys, 0, TRB_EVAL_CTX, slot_id, 0, &ev);
        }
    }

    /* Read full 18-byte Device Descriptor */
    u8 dev_class = 0;
    u16 vid = 0, pid = 0;
    memset(buf, 0, 18);
    if (ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                    0x80, 6, 0x0100, 0, 18, buf_phys)) {
        dev_class = buf[4];
        vid = (u16)buf[8] | ((u16)buf[9] << 8);
        pid = (u16)buf[10] | ((u16)buf[11] << 8);
    }

    /* Read 9-byte Configuration Descriptor header for exact wTotalLength */
    memset(buf, 0, 16);
    if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                     0x80, 6, 0x0200, 0, 9, buf_phys)) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }
    u8 cfg_val = buf[5];
    u16 total_len = (u16)buf[2] | ((u16)buf[3] << 8);
    if (total_len < 9) total_len = 9;
    if (total_len > MAX_CFG_BUF) total_len = MAX_CFG_BUF;

    memset(buf, 0, total_len);
    if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                     0x80, 6, 0x0200, 0, total_len, buf_phys)) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    /* USB Hub (class 9): enumerate downstream ports (depth < 2) */
    if (dev_class == 9 && depth < 2) {
        enumerate_hub(c, slot_id, root_port, route, speed, tt_hub_slot, tt_port, depth,
                      ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                      dev_ctx_phys, in_ctx, in_ctx_phys, buf, buf_phys, cfg_val, total_len);
        return;
    }

    /* Match up to 4 HID interfaces per device (supports composite kbd+mouse+Protocol=0 touchpad) */
    typedef struct {
        bool is_mouse;
        bool valid;
        u8   protocol;
        u8   iface_num;
        u8   iface_subclass;
        u8   ep_addr;
        u16  ep_mps;
        u16  hid_desc_len;
        HidPointerLayout layout;
    } FoundHid;
    FoundHid found[4];
    int found_cnt = 0;
    memset(found, 0, sizeof(found));

    bool in_hid = false;
    bool cur_is_mouse = false;
    u8 cur_proto = 0;
    u8 cur_iface_num = 0;
    u8 cur_iface_subclass = 0;
    u16 cur_desc_len = 0;
    bool cur_taken = false;

    for (u16 pos = 0; pos + 2 <= total_len; ) {
        u8 dlen = buf[pos];
        u8 dtype = buf[pos + 1];
        if (dlen < 2 || pos + dlen > total_len) break;
        if (dtype == 4 && dlen >= 9) { /* Interface */
            u8 icls = buf[pos + 5];
            u8 isub = buf[pos + 6];
            u8 ipro = buf[pos + 7];
            in_hid = (icls == 3 && (ipro == 0 || ipro == 1 || ipro == 2));
            cur_is_mouse = (ipro == 2 || ipro == 0);
            cur_proto = ipro;
            cur_iface_num = buf[pos + 2];
            cur_iface_subclass = isub;
            cur_desc_len = 0;
            cur_taken = false;
        } else if (dtype == 0x21 && dlen >= 9 && in_hid) { /* HID Class Descriptor */
            cur_desc_len = (u16)buf[pos + 7] | ((u16)buf[pos + 8] << 8);
        } else if (dtype == 5 && dlen >= 7 && in_hid && !cur_taken && found_cnt < 4) {
            u8 addr = buf[pos + 2];
            u8 attr = buf[pos + 3];
            if ((addr & 0x80) && ((attr & 0x3) == 3)) { /* Interrupt IN */
                found[found_cnt].valid = true;
                found[found_cnt].is_mouse = cur_is_mouse;
                found[found_cnt].protocol = cur_proto;
                found[found_cnt].iface_num = cur_iface_num;
                found[found_cnt].iface_subclass = cur_iface_subclass;
                found[found_cnt].ep_addr = addr;
                found[found_cnt].hid_desc_len = cur_desc_len;
                u16 mps = (u16)buf[pos + 4] | ((u16)buf[pos + 5] << 8);
                found[found_cnt].ep_mps = mps > 0 ? mps : 8;
                found_cnt++;
                cur_taken = true;
            }
        }
        pos += dlen;
    }

    if (found_cnt == 0) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    if (!ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                     0x00, 9, cfg_val, 0, 0, 0)) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    /* For Protocol=0 HID interfaces, fetch & parse Report Descriptor to bind touchpads/tablets */
    int kept = 0;
    for (int fi = 0; fi < found_cnt; fi++) {
        if (found[fi].protocol == 0) {
            u16 rlen = found[fi].hid_desc_len;
            if (rlen == 0 || rlen > 1024) rlen = 256;
            memset(buf, 0, rlen);
            if (ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                            0x81, 6, 0x2200, found[fi].iface_num, rlen, buf_phys) &&
                hid_parse_descriptor(buf, rlen, &found[fi].layout)) {
                found[fi].is_mouse = true;
                if (found[fi].layout.input_mode_report_id > 0) {
                    u8 mode_pkt[2] = { found[fi].layout.input_mode_report_id, 0x03 };
                    memcpy(buf, mode_pkt, 2);
                    ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                                0x21, 9, (u16)(0x0300U | found[fi].layout.input_mode_report_id),
                                found[fi].iface_num, 2, buf_phys);
                }
                kept++;
            } else {
                found[fi].valid = false;
            }
        } else {
            kept++;
        }
    }

    if (kept == 0) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    u64 int_phys_arr[4] = { 0, 0, 0, 0 };
    u64 rep_phys_arr[4] = { 0, 0, 0, 0 };
    u8  dci_arr[4] = { 0, 0, 0, 0 };
    u32 add_flags = (1U << 0);
    u8  max_dci = 1;

    for (int fi = 0; fi < found_cnt; fi++) {
        if (!found[fi].valid) continue;
        if (found[fi].iface_subclass == 1 && found[fi].protocol != 0) {
            /* SET_PROTOCOL(0 = Boot Protocol) for Boot SubClass keyboards & mice */
            ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                        0x21, 11, 0, found[fi].iface_num, 0, 0);
        }
        ep0_control(c, slot_id, ep0_ring, ep0_phys, &ep0_enq, &ep0_cyc,
                    0x21, 10, 0, found[fi].iface_num, 0, 0);

        u8 ep_num = found[fi].ep_addr & 0x0F;
        u8 dci = (u8)(ep_num * 2 + 1);
        int_phys_arr[fi] = pmm_alloc_zero_below(0x100000000ULL);
        rep_phys_arr[fi] = pmm_alloc_zero_below(0x100000000ULL);
        if (!int_phys_arr[fi] || !rep_phys_arr[fi]) {
            if (int_phys_arr[fi]) pmm_free_frame(int_phys_arr[fi]);
            if (rep_phys_arr[fi]) pmm_free_frame(rep_phys_arr[fi]);
            int_phys_arr[fi] = rep_phys_arr[fi] = 0;
            continue;
        }
        dci_arr[fi] = dci;
        add_flags |= (1U << dci);
        if (dci > max_dci) max_dci = dci;
    }

    if (add_flags == (1U << 0)) {
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    memset(in_ctx, 0, PAGE_SIZE);
    ctx_ptr(c, in_ctx, 0)[1] = add_flags;
    memcpy(ctx_ptr(c, in_ctx, 1), ctx_ptr(c, (u8 *)phys_to_virt(dev_ctx_phys), 0), c->ctx_size);
    u32 *sctx = ctx_ptr(c, in_ctx, 1);
    sctx[0] = (sctx[0] & ~(0x1FU << 27)) | ((u32)max_dci << 27);

    for (int fi = 0; fi < found_cnt; fi++) {
        if (dci_arr[fi] == 0) continue;
        u32 *ectx = ctx_ptr(c, in_ctx, (usize)dci_arr[fi] + 1);
        u16 mps = found[fi].ep_mps;
        ectx[0] = (7U << 16); /* 16 ms polling interval */
        ectx[1] = (3U << 1) | (7U << 3) /* Interrupt IN */ | ((u32)mps << 16);
        ectx[2] = (u32)(int_phys_arr[fi] & 0xFFFFFFF0ULL) | 1U;
        ectx[3] = (u32)(int_phys_arr[fi] >> 32);
        ectx[4] = (u32)mps | ((u32)mps << 16);
    }

    if (!cmd_exec(c, in_ctx_phys, 0, TRB_CONFIG_EP, slot_id, 0, &ev)) {
        for (int fi = 0; fi < found_cnt; fi++) {
            if (int_phys_arr[fi]) pmm_free_frame(int_phys_arr[fi]);
            if (rep_phys_arr[fi]) pmm_free_frame(rep_phys_arr[fi]);
        }
        release_slot(c, slot_id, dev_ctx_phys, in_ctx_phys, ep0_phys, buf_phys);
        return;
    }

    for (int fi = 0; fi < found_cnt; fi++) {
        if (dci_arr[fi] == 0) continue;
        if (c->dev_count >= MAX_HID_DEVS) {
            pmm_free_frame(int_phys_arr[fi]);
            pmm_free_frame(rep_phys_arr[fi]);
            continue;
        }
        HidDev *k = &c->devs[c->dev_count++];
        memset(k, 0, sizeof(*k));
        k->active = true;
        k->is_mouse = found[fi].is_mouse;
        k->protocol = found[fi].protocol;
        k->ptr.layout = found[fi].layout;
        k->ctrl_idx = c->index;
        k->slot_id = slot_id;
        k->root_port = root_port;
        k->route = route;
        k->speed = speed;
        k->ep_id = dci_arr[fi];
        k->ep_num = found[fi].ep_addr & 0x0F;
        k->iface_num = found[fi].iface_num;
        k->max_pkt = found[fi].ep_mps > 64 ? 64 : found[fi].ep_mps;
        k->vid = vid;
        k->pid = pid;
        k->int_ring = (XhciTrb *)phys_to_virt(int_phys_arr[fi]);
        k->int_ring_phys = int_phys_arr[fi];
        k->int_enq = 0;
        k->int_cycle = 1;
        k->report_buf = (u8 *)phys_to_virt(rep_phys_arr[fi]);
        k->report_phys = rep_phys_arr[fi];
        k->dev_ctx_phys = dev_ctx_phys;

        k->int_ring[0].param = k->report_phys;
        k->int_ring[0].status = k->max_pkt;
        k->int_ring[0].control = (TRB_NORMAL << 10) | (1U << 5) | 1U;
        k->int_enq = 1;
        __asm__ volatile("mfence" ::: "memory");
        ring_doorbell(c, slot_id, k->ep_id);

        if (k->is_mouse) c->mouse_count++;
        else c->kbd_count++;

        const char *label = !k->is_mouse ? "Keyboard"
                            : (k->protocol == 0 ? (k->ptr.layout.is_touchpad ? "Touchpad" : "Pointer")
                                                : "Mouse");
        kprintf("[xHCI%u] HID %s %04x:%04x port=%u route=0x%x slot=%u ep=%u proto=%u\n",
                c->index, label, vid, pid, root_port, route, slot_id, k->ep_num, (u32)k->protocol);
    }
    input_set_source_status("USB xHCI", (c->mouse_count > 0 && c->kbd_count > 0)
                                            ? "keyboard + mouse active"
                                            : (c->mouse_count > 0 ? "mouse active"
                                                                  : "keyboard active"));
}

static void probe_root_port(XhciCtrl *c, u8 port_num) {
    if (port_num == 0 || port_num > c->max_ports || port_num > MAX_ROOT_PORTS) return;
    u32 portsc_off = XHCI_OP_PORTSC + (u32)(port_num - 1) * 0x10;
    u32 portsc = mmio_r32(c->op, portsc_off);
    if (!(portsc & 1U)) return; /* CCS = 0 */

    c->port_probed[port_num - 1] = true;

    if (!(portsc & (1U << 1))) { /* PED = 0 */
        u32 rw = portsc & 0x0E01C3E0U;
        mmio_w32(c->op, portsc_off, rw | (1U << 4)); /* PR */
        u64 deadline = timer_now_ns() + 100000000ULL;
        while (timer_now_ns() < deadline) {
            portsc = mmio_r32(c->op, portsc_off);
            if (!(portsc & (1U << 4)) && (portsc & (1U << 1))) break;
            timer_busy_wait_us(500);
        }
    }
    portsc = mmio_r32(c->op, portsc_off);
    /* Clear RW1C status-change bits without clobbering PP/PED */
    mmio_w32(c->op, portsc_off, (portsc & 0x0E01C3E0U) | 0x00FE0000U);
    if (!(portsc & (1U << 1))) return;
    u8 speed = (u8)((portsc >> 10) & 0xF);

    enumerate_device(c, port_num, 0, speed, 0, 0, 0);
}

static void xhci_poll_thread(void *arg) {
    (void)arg;
    for (;;) {
        for (u32 ci = 0; ci < g_ctrl_count; ci++) {
            XhciCtrl *c = &g_ctrls[ci];
            if (!c->present) continue;
            XhciTrb ev;
            while (poll_event(c, &ev)) {
                u32 type = (ev.control >> 10) & 0x3F;
                if (type == TRB_TRANSFER_EVENT) {
                    handle_transfer_event(c, &ev);
                } else if (type == TRB_PORT_STATUS_CHANGE) {
                    u8 port_id = (u8)((ev.param >> 24) & 0xFF);
                    if (port_id >= 1 && port_id <= c->max_ports && port_id <= MAX_ROOT_PORTS) {
                        u32 portsc = mmio_r32(c->op, XHCI_OP_PORTSC + (u32)(port_id - 1) * 0x10);
                        if (!(portsc & 1U)) {
                            c->port_probed[port_id - 1] = false;
                        } else if (!c->port_probed[port_id - 1]) {
                            timer_busy_wait_us(50000);
                            probe_root_port(c, port_id);
                        }
                    }
                }
            }
        }
        sched_sleep_ms(10);
    }
}

static void xhci_init_one(const PciDevice *dev) {
    if (g_ctrl_count >= MAX_XHCI_CTRLS || !dev || dev->bar[0] == 0) return;

    XhciCtrl *c = &g_ctrls[g_ctrl_count];
    memset(c, 0, sizeof(*c));
    c->index = (u8)g_ctrl_count;
    c->bus = dev->bus;
    c->dev = dev->dev;
    c->func = dev->func;
    c->vendor = dev->vendor_id;
    c->device = dev->device_id;

    pci_enable_mmio_busmaster(dev);

    usize map_sz = dev->bar_size[0] >= 0x10000 ? (usize)dev->bar_size[0] : 0x10000;
    if (map_sz > 0x100000) map_sz = 0x100000;
    c->cap = (volatile u8 *)vmm_map_mmio(dev->bar[0], map_sz);

    u8 cap_len = c->cap[XHCI_CAP_CAPLENGTH];
    c->hci_ver = (u16)(mmio_r32(c->cap, 0) >> 16);
    u32 hcs1 = mmio_r32(c->cap, XHCI_CAP_HCSPARAMS1);
    u32 hcs2 = mmio_r32(c->cap, XHCI_CAP_HCSPARAMS2);
    u32 hcc1 = mmio_r32(c->cap, XHCI_CAP_HCCPARAMS1);
    u32 db_off = mmio_r32(c->cap, XHCI_CAP_DBOFF) & ~0x3U;
    u32 rt_off = mmio_r32(c->cap, XHCI_CAP_RTSOFF) & ~0x1FU;

    c->op = c->cap + cap_len;
    c->db = (volatile u32 *)(c->cap + db_off);
    c->rt = c->cap + rt_off;
    c->max_slots = (u8)(hcs1 & 0xFF);
    if (c->max_slots > 32) c->max_slots = 32;
    c->max_ports = (u8)((hcs1 >> 24) & 0xFF);
    c->ctx_size = (hcc1 & (1U << 2)) ? 64 : 32;
    c->scratchpads = ((hcs2 >> 21) & 0x1F) | (((hcs2 >> 27) & 0x1F) << 5);

    bios_handoff(c);

    /* Halt & Reset controller */
    u32 cmd = mmio_r32(c->op, XHCI_OP_USBCMD);
    cmd &= ~1U;
    mmio_w32(c->op, XHCI_OP_USBCMD, cmd);
    for (int i = 0; i < 200; i++) {
        if (mmio_r32(c->op, XHCI_OP_USBSTS) & 1U) break;
        timer_busy_wait_us(1000);
    }
    mmio_w32(c->op, XHCI_OP_USBCMD, 1U << 1); /* HCRST */
    for (int i = 0; i < 500; i++) {
        u32 cm = mmio_r32(c->op, XHCI_OP_USBCMD);
        u32 st = mmio_r32(c->op, XHCI_OP_USBSTS);
        if (!(cm & (1U << 1)) && !(st & (1U << 11))) break;
        timer_busy_wait_us(1000);
    }

    mmio_w32(c->op, XHCI_OP_CONFIG, c->max_slots);

    c->dcbaa_phys = pmm_alloc_zero_below(0x100000000ULL);
    c->cmd_phys   = pmm_alloc_zero_below(0x100000000ULL);
    c->evt_phys   = pmm_alloc_zero_below(0x100000000ULL);
    c->erst_phys  = pmm_alloc_zero_below(0x100000000ULL);
    if (!c->dcbaa_phys || !c->cmd_phys || !c->evt_phys || !c->erst_phys) return;

    c->dcbaa = (u64 *)phys_to_virt(c->dcbaa_phys);
    c->cmd_ring = (XhciTrb *)phys_to_virt(c->cmd_phys);
    c->evt_ring = (XhciTrb *)phys_to_virt(c->evt_phys);
    c->cmd_cycle = 1;
    c->evt_cycle = 1;

    if (c->scratchpads > 0 && c->scratchpads <= 256) {
        u64 sp_arr_phys = pmm_alloc_zero_below(0x100000000ULL);
        if (sp_arr_phys) {
            u64 *sp_arr = (u64 *)phys_to_virt(sp_arr_phys);
            for (u32 i = 0; i < c->scratchpads; i++) {
                sp_arr[i] = pmm_alloc_zero_below(0x100000000ULL);
            }
            c->dcbaa[0] = sp_arr_phys;
        }
    }

    mmio_w64(c->op, XHCI_OP_DCBAAP, c->dcbaa_phys);
    mmio_w64(c->op, XHCI_OP_CRCR, c->cmd_phys | 1ULL);

    XhciErstEntry *erst = (XhciErstEntry *)phys_to_virt(c->erst_phys);
    erst[0].ring_base = c->evt_phys;
    erst[0].ring_size = RING_TRBS;
    erst[0].reserved = 0;

    mmio_w32(c->rt, 0x20 + 0x08, 1);
    mmio_w64(c->rt, 0x20 + 0x18, c->evt_phys);
    mmio_w64(c->rt, 0x20 + 0x10, c->erst_phys);
    mmio_w32(c->rt, 0x20 + 0x00, 0);

    /* Start controller */
    mmio_w32(c->op, XHCI_OP_USBCMD, 1U);
    for (int i = 0; i < 200; i++) {
        if (!(mmio_r32(c->op, XHCI_OP_USBSTS) & 1U)) break;
        timer_busy_wait_us(1000);
    }

    c->present = true;
    g_ctrl_count++;
    kprintf("[xHCI%u] %02x:%02x.%u %04x:%04x v%x.%x (slots=%u ports=%u ctx=%zuB sp=%u)\n",
            c->index, c->bus, c->dev, c->func, c->vendor, c->device,
            (c->hci_ver >> 8), (c->hci_ver & 0xFF),
            c->max_slots, c->max_ports, c->ctx_size, c->scratchpads);

    /* Allow root hub port power/debounce on real Intel hardware */
    timer_busy_wait_us(100000);
    for (u8 p = 1; p <= c->max_ports; p++) {
        probe_root_port(c, p);
    }
}

void xhci_init(void) {
    memset(g_ctrls, 0, sizeof(g_ctrls));
    g_ctrl_count = 0;

    u32 n = pci_device_count();
    for (u32 i = 0; i < n; i++) {
        const PciDevice *d = pci_device(i);
        if (d && d->class_code == 0x0C && d->subclass == 0x03 && d->prog_if == 0x30) {
            xhci_init_one(d);
        }
    }
    if (g_ctrl_count == 0) {
        kprintf("[xHCI] No USB xHCI controllers found\n");
    }
}

void xhci_start_poll_thread(void) {
    /* Always start polling when any xHCI controller exists (supports hot-plug!) */
    if (g_ctrl_count == 0) return;
    thread_create_kernel("xhci-poll", xhci_poll_thread, NULL);
}

bool xhci_present(void) {
    return g_ctrl_count > 0;
}

u32 xhci_kbd_count(void) {
    u32 total = 0;
    for (u32 i = 0; i < g_ctrl_count; i++) total += g_ctrls[i].kbd_count;
    return total;
}

static usize x_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize x_u64(char *dst, usize pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

static usize x_hex(char *dst, usize pos, usize cap, u64 v, int w) {
    static const char h[] = "0123456789abcdef";
    for (int i = w - 1; i >= 0 && pos + 1 < cap; i--) dst[pos++] = h[(v >> (i * 4)) & 0xF];
    return pos;
}

u32 xhci_status_text(char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    usize pos = 0;
    if (g_ctrl_count == 0) {
        pos = x_str(buf, pos, max_len, "  No xHCI controller detected\n");
        buf[pos] = 0;
        return (u32)pos;
    }
    for (u32 ci = 0; ci < g_ctrl_count; ci++) {
        XhciCtrl *c = &g_ctrls[ci];
        pos = x_str(buf, pos, max_len, "  xHCI");
        pos = x_u64(buf, pos, max_len, c->index);
        pos = x_str(buf, pos, max_len, " ");
        pos = x_hex(buf, pos, max_len, c->bus, 2);
        pos = x_str(buf, pos, max_len, ":");
        pos = x_hex(buf, pos, max_len, c->dev, 2);
        pos = x_str(buf, pos, max_len, ".");
        pos = x_hex(buf, pos, max_len, c->func, 1);
        pos = x_str(buf, pos, max_len, " ");
        pos = x_hex(buf, pos, max_len, c->vendor, 4);
        pos = x_str(buf, pos, max_len, ":");
        pos = x_hex(buf, pos, max_len, c->device, 4);
        pos = x_str(buf, pos, max_len, " ports=");
        pos = x_u64(buf, pos, max_len, c->max_ports);
        pos = x_str(buf, pos, max_len, " ctx=");
        pos = x_u64(buf, pos, max_len, c->ctx_size);
        pos = x_str(buf, pos, max_len, "B sp=");
        pos = x_u64(buf, pos, max_len, c->scratchpads);
        pos = x_str(buf, pos, max_len, " hubs=");
        pos = x_u64(buf, pos, max_len, c->hub_count);
        pos = x_str(buf, pos, max_len, " kbds=");
        pos = x_u64(buf, pos, max_len, c->kbd_count);
        pos = x_str(buf, pos, max_len, " mice=");
        pos = x_u64(buf, pos, max_len, c->mouse_count);
        pos = x_str(buf, pos, max_len, "\n");
        for (u32 i = 0; i < c->dev_count; i++) {
            HidDev *k = &c->devs[i];
            pos = x_str(buf, pos, max_len, k->is_mouse ? "    - HID mouse " : "    - HID kbd ");
            pos = x_hex(buf, pos, max_len, k->vid, 4);
            pos = x_str(buf, pos, max_len, ":");
            pos = x_hex(buf, pos, max_len, k->pid, 4);
            pos = x_str(buf, pos, max_len, " port=");
            pos = x_u64(buf, pos, max_len, k->root_port);
            pos = x_str(buf, pos, max_len, " route=0x");
            pos = x_hex(buf, pos, max_len, k->route, 4);
            pos = x_str(buf, pos, max_len, " slot=");
            pos = x_u64(buf, pos, max_len, k->slot_id);
            pos = x_str(buf, pos, max_len, " ep=");
            pos = x_u64(buf, pos, max_len, k->ep_num);
            pos = x_str(buf, pos, max_len, "\n");
        }
    }
    buf[pos] = 0;
    return (u32)pos;
}
