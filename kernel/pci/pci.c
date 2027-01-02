#include "pci.h"
#include "acpi/acpi.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "time/timer.h"
#include "arch/x86_64/cpu.h"
#include "console/kprintf.h"
#include "lib/string.h"

#define PCI_CFG_ADDR 0xCF8
#define PCI_CFG_DATA 0xCFC

static inline void outl(u16 port, u32 val) {
    __asm__ volatile("outl %0, %1" :: "a"(val), "Nd"(port));
}

static PciDevice g_devs[PCI_MAX_DEVICES];
static u32 g_dev_count = 0;
static u64 g_fb_phys = 0;
static u64 g_fb_size = 0;

/* Map ECAM lazily per bus page window so we do not waste huge MMIO virtual space */
static u64 g_ecam_phys = 0;
static u8  g_ecam_start_bus = 0;
static u8  g_ecam_end_bus = 0;
static volatile u8 *g_ecam_bus_map[256];

static volatile u8 *ecam_bus_base(u8 bus) {
    if (g_ecam_phys == 0 || bus < g_ecam_start_bus || bus > g_ecam_end_bus) return NULL;
    if (!g_ecam_bus_map[bus]) {
        /* 1 bus = 32 devices * 8 funcs * 4 KiB = 1 MiB */
        u64 bus_phys = g_ecam_phys + ((u64)(bus - g_ecam_start_bus) << 20);
        g_ecam_bus_map[bus] = (volatile u8 *)vmm_map_mmio(bus_phys, 0x100000);
    }
    return g_ecam_bus_map[bus];
}

static u32 legacy_addr(u8 bus, u8 dev, u8 func, u16 offset) {
    return (1U << 31) | ((u32)bus << 16) | ((u32)dev << 11) |
           ((u32)func << 8) | (offset & 0xFCU);
}

u32 pci_cfg_read32(u8 bus, u8 dev, u8 func, u16 offset) {
    volatile u8 *base = ecam_bus_base(bus);
    if (base && offset <= 0xFFC) {
        usize off = ((usize)dev << 15) | ((usize)func << 12) | (offset & ~3U);
        return *(volatile u32 *)(base + off);
    }
    if (offset > 0xFC) return 0xFFFFFFFFU;
    outl(PCI_CFG_ADDR, legacy_addr(bus, dev, func, offset));
    return inl(PCI_CFG_DATA);
}

void pci_cfg_write32(u8 bus, u8 dev, u8 func, u16 offset, u32 val) {
    volatile u8 *base = ecam_bus_base(bus);
    if (base && offset <= 0xFFC) {
        usize off = ((usize)dev << 15) | ((usize)func << 12) | (offset & ~3U);
        *(volatile u32 *)(base + off) = val;
        return;
    }
    if (offset > 0xFC) return;
    outl(PCI_CFG_ADDR, legacy_addr(bus, dev, func, offset));
    outl(PCI_CFG_DATA, val);
}

u16 pci_cfg_read16(u8 bus, u8 dev, u8 func, u16 offset) {
    u32 v = pci_cfg_read32(bus, dev, func, offset & ~3U);
    return (u16)(v >> ((offset & 2U) * 8));
}

u8 pci_cfg_read8(u8 bus, u8 dev, u8 func, u16 offset) {
    u32 v = pci_cfg_read32(bus, dev, func, offset & ~3U);
    return (u8)(v >> ((offset & 3U) * 8));
}

void pci_cfg_write16(u8 bus, u8 dev, u8 func, u16 offset, u16 val) {
    u32 cur = pci_cfg_read32(bus, dev, func, offset & ~3U);
    u32 shift = (offset & 2U) * 8;
    cur = (cur & ~(0xFFFFU << shift)) | ((u32)val << shift);
    pci_cfg_write32(bus, dev, func, offset & ~3U, cur);
}

void pci_enable_mmio_busmaster(const PciDevice *d) {
    u16 cmd = pci_cfg_read16(d->bus, d->dev, d->func, 0x04);
    cmd |= (1U << 1) | (1U << 2); /* Memory Space + Bus Master */
    pci_cfg_write16(d->bus, d->dev, d->func, 0x04, cmd);
}

void pci_disable_intx(const PciDevice *d) {
    if (!d) return;
    u16 cmd = pci_cfg_read16(d->bus, d->dev, d->func, 0x04);
    cmd |= (1U << 10); /* Interrupt Disable */
    pci_cfg_write16(d->bus, d->dev, d->func, 0x04, cmd);
}

bool pci_enable_msi(const PciDevice *d, u8 vector, u32 dest_apic_id) {
    if (!d || !d->has_msi || d->msi_offset < 0x40) return false;
    u16 off = d->msi_offset;
    u16 ctrl = pci_cfg_read16(d->bus, d->dev, d->func, (u16)(off + 2));
    bool is64 = (ctrl & (1U << 7)) != 0;
    u32 addr_lo = 0xFEE00000U | ((dest_apic_id & 0xFFU) << 12);

    /* Clear MSI Enable while programming address/data */
    pci_cfg_write16(d->bus, d->dev, d->func, (u16)(off + 2), (u16)(ctrl & ~1U));
    pci_cfg_write32(d->bus, d->dev, d->func, (u16)(off + 4), addr_lo);
    if (is64) {
        pci_cfg_write32(d->bus, d->dev, d->func, (u16)(off + 8), 0U);
        pci_cfg_write16(d->bus, d->dev, d->func, (u16)(off + 12), (u16)vector);
    } else {
        pci_cfg_write16(d->bus, d->dev, d->func, (u16)(off + 8), (u16)vector);
    }
    /* Request 1 vector (MME=000) and enable MSI */
    ctrl = (u16)((ctrl & ~(7U << 4)) | 1U);
    pci_cfg_write16(d->bus, d->dev, d->func, (u16)(off + 2), ctrl);
    pci_disable_intx(d);
    return true;
}

void pci_disable_aspm(const PciDevice *d) {
    if (!d) return;
    u16 status = pci_cfg_read16(d->bus, d->dev, d->func, 0x06);
    if (!(status & (1U << 4))) return;
    u8 ptr = pci_cfg_read8(d->bus, d->dev, d->func, 0x34) & 0xFC;
    for (int i = 0; i < 48 && ptr != 0; i++) {
        u8 id = pci_cfg_read8(d->bus, d->dev, d->func, ptr);
        if (id == 0x10) { /* PCI Express Capability */
            u16 lnkctl = pci_cfg_read16(d->bus, d->dev, d->func, (u16)(ptr + 0x10));
            u16 mask = 0x03U | (1U << 8); /* ASPM L0s/L1 + Enable Clock PM */
            if (lnkctl & mask) {
                pci_cfg_write16(d->bus, d->dev, d->func, (u16)(ptr + 0x10),
                                (u16)(lnkctl & ~mask));
                timer_busy_wait_us(1000);
            }
            return;
        }
        ptr = pci_cfg_read8(d->bus, d->dev, d->func, (u16)(ptr + 1)) & 0xFC;
    }
}

void pci_clear_bar0(const PciDevice *d, u16 orig_cmd) {
    if (!d) return;
    PciDevice *m = NULL;
    for (u32 i = 0; i < g_dev_count; i++) {
        if (g_devs[i].bus == d->bus && g_devs[i].dev == d->dev && g_devs[i].func == d->func) {
            m = &g_devs[i];
            break;
        }
    }
    if (!m || m->header_type != 0x00 || m->class_code == 0x03) return;
    u32 raw_lo = pci_cfg_read32(m->bus, m->dev, m->func, 0x10);
    bool is64 = ((raw_lo & 1U) == 0 && ((raw_lo >> 1) & 3U) == 2U);
    pci_cfg_write16(m->bus, m->dev, m->func, 0x04, orig_cmd & ~0x3U);
    pci_cfg_write32(m->bus, m->dev, m->func, 0x10, 0);
    if (is64) pci_cfg_write32(m->bus, m->dev, m->func, 0x14, 0);
    pci_cfg_write16(m->bus, m->dev, m->func, 0x04, orig_cmd);
    m->bar[0] = 0;
    m->bar_size[0] = 0;
}

void pci_set_power_d0(const PciDevice *d) {
    if (!d) return;
    u16 status = pci_cfg_read16(d->bus, d->dev, d->func, 0x06);
    if (!(status & (1U << 4))) return;
    u8 ptr = pci_cfg_read8(d->bus, d->dev, d->func, 0x34) & 0xFC;
    for (int i = 0; i < 48 && ptr != 0; i++) {
        u8 id = pci_cfg_read8(d->bus, d->dev, d->func, ptr);
        if (id == 0x01) { /* PCI Power Management */
            u16 pmcsr = pci_cfg_read16(d->bus, d->dev, d->func, (u16)(ptr + 4));
            if ((pmcsr & 0x03U) != 0) {
                pci_cfg_write16(d->bus, d->dev, d->func, (u16)(ptr + 4), pmcsr & ~0x03U);
                timer_busy_wait_us(12000);
            }
            return;
        }
        ptr = pci_cfg_read8(d->bus, d->dev, d->func, (u16)(ptr + 1)) & 0xFC;
    }
}

void pci_set_fb_range(u64 phys, u64 size) {
    g_fb_phys = phys;
    g_fb_size = size;
}

static bool range_conflicts(u64 base, u64 sz) {
    if (sz == 0 || base + sz < base) return true;
    u64 end = base + sz;
    u64 max_ram = pmm_max_phys();
    if (max_ram != 0 && base < max_ram) return true;

    if (g_fb_phys != 0 && g_fb_size != 0) {
        u64 fb_end = g_fb_phys + g_fb_size;
        if (base < fb_end && end > g_fb_phys) return true;
    }

    for (u32 i = 0; i < g_dev_count; i++) {
        const PciDevice *od = &g_devs[i];
        for (int b = 0; b < 6; b++) {
            if (od->bar_is_io[b] || od->bar[b] == 0) continue;
            u64 osz = od->bar_size[b];
            if (osz == 0) {
                if (od->class_code == 0x03) {
                    /* Intel UHD GTTMMADR (BAR0) is 16 MiB; GMADR aperture (BAR2+) is 256 MiB */
                    osz = (b == 0) ? 0x01000000ULL : 0x10000000ULL;
                } else {
                    osz = 0x10000ULL;
                }
            }
            u64 ob = od->bar[b];
            u64 oe = ob + osz;
            if (oe < ob) oe = ~0ULL;
            if (base < oe && end > ob) return true;
        }
    }
    return false;
}

u64 pci_assign_bar0(const PciDevice *d, bool prefer_gap) {
    if (!d) return 0;
    PciDevice *m = NULL;
    for (u32 i = 0; i < g_dev_count; i++) {
        if (g_devs[i].bus == d->bus && g_devs[i].dev == d->dev && g_devs[i].func == d->func) {
            m = &g_devs[i];
            break;
        }
    }
    if (!m || m->header_type != 0x00 || m->class_code == 0x03) return 0;

    pci_set_power_d0(m);

    u32 raw_lo = pci_cfg_read32(m->bus, m->dev, m->func, 0x10);
    u32 raw_hi = pci_cfg_read32(m->bus, m->dev, m->func, 0x14);
    if (raw_lo & 1U) return 0; /* I/O BAR not handled */
    bool is64 = (((raw_lo >> 1) & 3U) == 2U);
    u64 cur = (raw_lo & ~0xFULL) | (is64 ? ((u64)raw_hi << 32) : 0);
    if (cur != 0 && !prefer_gap) {
        m->bar[0] = cur;
        return cur;
    }

    /* Probe BAR0 size safely */
    u16 orig_cmd = pci_cfg_read16(m->bus, m->dev, m->func, 0x04);
    pci_cfg_write16(m->bus, m->dev, m->func, 0x04, orig_cmd & ~0x3U);
    pci_cfg_write32(m->bus, m->dev, m->func, 0x10, 0xFFFFFFFFU);
    if (is64) pci_cfg_write32(m->bus, m->dev, m->func, 0x14, 0xFFFFFFFFU);
    u32 sz_lo = pci_cfg_read32(m->bus, m->dev, m->func, 0x10);
    u32 sz_hi = is64 ? pci_cfg_read32(m->bus, m->dev, m->func, 0x14) : 0xFFFFFFFFU;
    pci_cfg_write32(m->bus, m->dev, m->func, 0x10, raw_lo);
    if (is64) pci_cfg_write32(m->bus, m->dev, m->func, 0x14, raw_hi);
    pci_cfg_write16(m->bus, m->dev, m->func, 0x04, orig_cmd);

    if (sz_lo == 0 || sz_lo == 0xFFFFFFFFU || (sz_lo & 1U)) return 0;
    is64 = (((sz_lo >> 1) & 3U) == 2U);
    u64 mask = is64 ? (((u64)sz_hi << 32) | (sz_lo & ~0xFULL))
                    : (0xFFFFFFFF00000000ULL | (sz_lo & ~0xFULL));
    u64 sz = (~mask) + 1ULL;
    if (sz == 0 || sz > 0x10000000ULL) return 0;
    u64 step = (sz < 0x1000ULL) ? 0x1000ULL : sz;

    u64 cand = 0;
    if (is64) {
        u64 min64 = ~0ULL;
        u64 max64_end = 0;
        for (u32 i = 0; i < g_dev_count; i++) {
            const PciDevice *od = &g_devs[i];
            if (od->bus != 0 || od->class_code == 0x03) continue;
            for (int b = 0; b < 6; b++) {
                if (od->bar_is_io[b] || od->bar[b] < 0x100000000ULL) continue;
                u64 osz = od->bar_size[b] ? od->bar_size[b] : 0x1000ULL;
                if (od->bar[b] < min64) min64 = od->bar[b];
                if (od->bar[b] + osz > max64_end) max64_end = od->bar[b] + osz;
            }
        }
        if (max64_end > 0) {
            if (prefer_gap && min64 < max64_end) {
                for (u64 a = ALIGN_UP(min64, step); a + sz <= max64_end; a += step) {
                    if (!range_conflicts(a, sz)) { cand = a; break; }
                }
            }
            if (cand == 0) {
                u64 start = ALIGN_UP(max64_end, step);
                u64 limit = max64_end + 0x200000ULL;
                for (u64 a = start; a + sz <= limit; a += step) {
                    if (!range_conflicts(a, sz)) { cand = a; break; }
                }
            }
        } else {
            for (u64 a = ALIGN_UP(0xFE020000ULL, step); a + sz <= 0xFE800000ULL; a += step) {
                if (!range_conflicts(a, sz)) { cand = a; break; }
            }
        }
    } else {
        u64 max32_end = 0;
        for (u32 i = 0; i < g_dev_count; i++) {
            const PciDevice *od = &g_devs[i];
            if (od->bus != 0 || od->class_code == 0x03) continue;
            for (int b = 0; b < 6; b++) {
                if (od->bar_is_io[b] || od->bar[b] == 0) continue;
                if (od->bar[b] >= 0x80000000ULL && od->bar[b] < 0xFE000000ULL) {
                    u64 osz = od->bar_size[b] ? od->bar_size[b] : 0x10000ULL;
                    if (od->bar[b] + osz > max32_end) max32_end = od->bar[b] + osz;
                }
            }
        }
        u64 start = max32_end ? ALIGN_UP(max32_end, step) : ALIGN_UP(0xFE020000ULL, step);
        u64 limit = max32_end ? (max32_end + 0x200000ULL) : 0xFE800000ULL;
        if (limit > 0xFEE00000ULL) limit = 0xFEE00000ULL;
        for (u64 a = start; a + sz <= limit; a += step) {
            if (!range_conflicts(a, sz)) { cand = a; break; }
        }
        if (cand == 0) {
            for (u64 a = ALIGN_UP(0xFE020000ULL, step); a + sz <= 0xFE800000ULL; a += step) {
                if (!range_conflicts(a, sz)) { cand = a; break; }
            }
        }
    }

    if (cand == 0) {
        kprintf("[PCI]  Failed to find free BAR0 range for %02x:%02x.%u (%04x:%04x sz=0x%lx)\n",
                m->bus, m->dev, m->func, m->vendor_id, m->device_id, sz);
        return 0;
    }

    pci_cfg_write16(m->bus, m->dev, m->func, 0x04, orig_cmd & ~0x3U);
    pci_cfg_write32(m->bus, m->dev, m->func, 0x10, (u32)(cand & ~0xFULL));
    if (is64) pci_cfg_write32(m->bus, m->dev, m->func, 0x14, (u32)(cand >> 32));
    pci_cfg_write16(m->bus, m->dev, m->func, 0x04, orig_cmd);

    u32 chk_lo = pci_cfg_read32(m->bus, m->dev, m->func, 0x10);
    u32 chk_hi = is64 ? pci_cfg_read32(m->bus, m->dev, m->func, 0x14) : 0;
    u64 latched = (chk_lo & ~0xFULL) | (is64 ? ((u64)chk_hi << 32) : 0);
    if (latched != (cand & ~0xFULL)) {
        kprintf("[PCI]  BAR0 write rejected for %02x:%02x.%u (want=0x%lx got=0x%lx)\n",
                m->bus, m->dev, m->func, cand, latched);
        return 0;
    }

    m->bar[0] = cand;
    m->bar_size[0] = sz;
    kprintf("[PCI]  Assigned BAR0 0x%lx (size=0x%lx) to %02x:%02x.%u (%04x:%04x)\n",
            cand, sz, m->bus, m->dev, m->func, m->vendor_id, m->device_id);
    return cand;
}

const char *pci_class_name(u8 c, u8 s, u8 p) {
    switch (c) {
    case 0x01:
        if (s == 0x06) return "SATA/AHCI";
        if (s == 0x08) return "NVMe";
        if (s == 0x09) return "UFS";
        return "Storage";
    case 0x02: return "Network";
    case 0x03: return "Display";
    case 0x04: return "Multimedia";
    case 0x06:
        if (s == 0x00) return "HostBridge";
        if (s == 0x01) return "ISA/LPC";
        if (s == 0x04) return "PCI-Bridge";
        return "Bridge";
    case 0x0C:
        if (s == 0x03 && p == 0x30) return "USB-xHCI";
        if (s == 0x03 && p == 0x20) return "USB-EHCI";
        if (s == 0x03) return "USB";
        if (s == 0x05) return "SMBus";
        return "SerialBus";
    default:
        return "Device";
    }
}

static void scan_caps(PciDevice *d) {
    u16 status = pci_cfg_read16(d->bus, d->dev, d->func, 0x06);
    if (!(status & (1U << 4))) return;
    u8 ptr = pci_cfg_read8(d->bus, d->dev, d->func, 0x34) & 0xFC;
    for (int i = 0; i < 48 && ptr != 0; i++) {
        u8 id = pci_cfg_read8(d->bus, d->dev, d->func, ptr);
        if (id == 0x05) { d->has_msi = true; d->msi_offset = ptr; }
        if (id == 0x11) { d->has_msix = true; d->msix_offset = ptr; }
        ptr = pci_cfg_read8(d->bus, d->dev, d->func, ptr + 1) & 0xFC;
    }
}

static void probe_function(u8 bus, u8 dev, u8 func) {
    u32 id = pci_cfg_read32(bus, dev, func, 0x00);
    u16 vendor = (u16)(id & 0xFFFF);
    if (vendor == 0xFFFF || vendor == 0x0000) return;
    if (g_dev_count >= PCI_MAX_DEVICES) return;

    PciDevice *d = &g_devs[g_dev_count++];
    memset(d, 0, sizeof(*d));
    d->bus = bus;
    d->dev = dev;
    d->func = func;
    d->vendor_id = vendor;
    d->device_id = (u16)(id >> 16);

    u32 class_reg = pci_cfg_read32(bus, dev, func, 0x08);
    d->revision = (u8)(class_reg & 0xFF);
    d->prog_if = (u8)((class_reg >> 8) & 0xFF);
    d->subclass = (u8)((class_reg >> 16) & 0xFF);
    d->class_code = (u8)((class_reg >> 24) & 0xFF);
    d->header_type = pci_cfg_read8(bus, dev, func, 0x0E) & 0x7F;

    u32 intr = pci_cfg_read32(bus, dev, func, 0x3C);
    d->irq_line = (u8)(intr & 0xFF);
    d->irq_pin = (u8)((intr >> 8) & 0xFF);

    if (d->header_type == 0x00) {
        u16 orig_cmd = pci_cfg_read16(bus, dev, func, 0x04);
        /* Read BAR addresses without disrupting active framebuffer BAR decode */
        bool is_display = (d->class_code == 0x03);
        for (int b = 0; b < 6; b++) {
            u16 off = (u16)(0x10 + b * 4);
            u32 raw = pci_cfg_read32(bus, dev, func, off);
            if (raw == 0 || raw == 0xFFFFFFFFU) continue;
            if (raw & 1U) {
                d->bar_is_io[b] = true;
                d->bar[b] = raw & ~0x3ULL;
                if (!is_display) {
                    pci_cfg_write16(bus, dev, func, 0x04, orig_cmd & ~0x3U);
                    pci_cfg_write32(bus, dev, func, off, 0xFFFFFFFFU);
                    u32 sz_lo = pci_cfg_read32(bus, dev, func, off);
                    pci_cfg_write32(bus, dev, func, off, raw);
                    pci_cfg_write16(bus, dev, func, 0x04, orig_cmd);
                    u32 masked = sz_lo & ~0x3U;
                    if (masked != 0 && masked != 0xFFFFFFFCU) {
                        u32 sz = (~masked + 1U) & 0xFFFFU;
                        if (sz != 0) d->bar_size[b] = sz;
                    }
                }
            } else {
                u32 mem_type = (raw >> 1) & 0x3;
                u64 addr = raw & ~0xFULL;
                u32 sz_lo = 0;
                if (!is_display) {
                    pci_cfg_write16(bus, dev, func, 0x04, orig_cmd & ~0x3U);
                    pci_cfg_write32(bus, dev, func, off, 0xFFFFFFFFU);
                    sz_lo = pci_cfg_read32(bus, dev, func, off);
                    pci_cfg_write32(bus, dev, func, off, raw);
                    pci_cfg_write16(bus, dev, func, 0x04, orig_cmd);
                }
                if (mem_type == 2 && b < 5) {
                    u32 hi = pci_cfg_read32(bus, dev, func, off + 4);
                    addr |= ((u64)hi << 32);
                    if (!is_display) {
                        u64 mask = ((u64)0xFFFFFFFFU << 32) | (sz_lo & ~0xFULL);
                        if (mask != 0) d->bar_size[b] = (~mask) + 1;
                    }
                    d->bar[b] = addr;
                    b++;
                } else {
                    d->bar[b] = addr;
                    if (!is_display && (sz_lo & ~0xFU)) {
                        d->bar_size[b] = (u64)(~(sz_lo & ~0xFU) + 1U);
                    }
                }
            }
        }
    }

    scan_caps(d);
}

void pci_init(void) {
    memset(g_devs, 0, sizeof(g_devs));
    memset(g_ecam_bus_map, 0, sizeof(g_ecam_bus_map));
    g_dev_count = 0;

    const AcpiInfo *ac = acpi_info();
    if (ac->mcfg_count > 0) {
        g_ecam_phys = ac->mcfg[0].base_addr;
        g_ecam_start_bus = ac->mcfg[0].start_bus;
        g_ecam_end_bus = ac->mcfg[0].end_bus;
    }

    /* Probe root bus 0 and any PCI-to-PCI secondary buses cleanly */
    u8 buses_to_scan[16];
    u32 bus_q = 1;
    bool seen[256];
    memset(seen, 0, sizeof(seen));
    buses_to_scan[0] = 0;
    seen[0] = true;

    for (u32 qi = 0; qi < bus_q; qi++) {
        u8 bus = buses_to_scan[qi];
        for (u8 dev = 0; dev < 32; dev++) {
            u16 v0 = pci_cfg_read16(bus, dev, 0, 0x00);
            if (v0 == 0xFFFF || v0 == 0x0000) continue;
            u8 ht = pci_cfg_read8(bus, dev, 0, 0x0E);
            u8 max_fn = (ht & 0x80) ? 8 : 1;
            for (u8 fn = 0; fn < max_fn; fn++) {
                u32 prev = g_dev_count;
                probe_function(bus, dev, fn);
                if (g_dev_count > prev) {
                    const PciDevice *d = &g_devs[prev];
                    if (d->class_code == 0x06 && d->subclass == 0x04 && bus_q < 16) {
                        u8 sec = pci_cfg_read8(bus, dev, fn, 0x19);
                        if (sec != 0 && !seen[sec]) {
                            seen[sec] = true;
                            buses_to_scan[bus_q++] = sec;
                        }
                    }
                }
            }
        }
    }

    kprintf("[PCI]  Enumerated %u PCI/PCIe devices (%s)\n",
            g_dev_count, g_ecam_phys ? "ECAM" : "legacy 0xCF8");
}

u32 pci_device_count(void) {
    return g_dev_count;
}

const PciDevice *pci_device(u32 idx) {
    if (idx >= g_dev_count) return NULL;
    return &g_devs[idx];
}

const PciDevice *pci_find_class(u8 class_code, u8 subclass, u8 prog_if) {
    for (u32 i = 0; i < g_dev_count; i++) {
        if (g_devs[i].class_code == class_code &&
            g_devs[i].subclass == subclass &&
            g_devs[i].prog_if == prog_if) {
            return &g_devs[i];
        }
    }
    return NULL;
}

bool pci_is_valid_mmio_bar(u64 phys, usize size) {
    if (size == 0 || size > (~0ULL) - phys) return false;
    u64 end = phys + size;
    for (u32 i = 0; i < g_dev_count; i++) {
        const PciDevice *d = &g_devs[i];
        for (int b = 0; b < 6; b++) {
            if (d->bar_is_io[b] || d->bar[b] == 0 || d->bar_size[b] == 0) continue;
            if (d->bar_size[b] > (~0ULL) - d->bar[b]) continue;
            u64 b_end = d->bar[b] + d->bar_size[b];
            if (phys >= d->bar[b] && end <= b_end) return true;
        }
    }
    return false;
}

bool pci_overlaps_mmio_bar(u64 phys, usize len) {
    if (len == 0) return true;
    u64 end = ((u64)len > (~0ULL) - phys) ? (~0ULL) : (phys + (u64)len);

    if (g_fb_phys != 0 && g_fb_size != 0) {
        u64 fb_end = (g_fb_size > (~0ULL) - g_fb_phys) ? (~0ULL) : (g_fb_phys + g_fb_size);
        if (phys < fb_end && end > g_fb_phys) return true;
    }

    for (u32 i = 0; i < g_dev_count; i++) {
        const PciDevice *d = &g_devs[i];
        for (int b = 0; b < 6; b++) {
            if (d->bar_is_io[b] || d->bar[b] == 0) continue;
            u64 osz = d->bar_size[b];
            if (osz == 0) {
                if (d->class_code == 0x03) {
                    osz = (b == 0) ? 0x01000000ULL : 0x10000000ULL;
                } else {
                    osz = 0x10000ULL;
                }
            }
            u64 ob = d->bar[b];
            u64 oe = (osz > (~0ULL) - ob) ? (~0ULL) : (ob + osz);
            if (phys < oe && end > ob) return true;
        }
    }
    return false;
}

bool pci_overlaps_io_bar(u64 base, u64 len) {
    if (len == 0) return true;
    u64 end = (len > (~0ULL) - base) ? (~0ULL) : (base + len);
    for (u32 i = 0; i < g_dev_count; i++) {
        const PciDevice *d = &g_devs[i];
        for (int b = 0; b < 6; b++) {
            if (!d->bar_is_io[b] || d->bar[b] == 0) continue;
            u64 bsz = d->bar_size[b] ? d->bar_size[b] : 0x20ULL;
            u64 ob = d->bar[b];
            u64 oe = (bsz > (~0ULL) - ob) ? (~0ULL) : (ob + bsz);
            if (base < oe && end > ob) return true;
        }
    }
    return false;
}

static usize p_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize p_hex(char *dst, usize pos, usize cap, u64 v, int width) {
    static const char h[] = "0123456789abcdef";
    for (int i = width - 1; i >= 0 && pos + 1 < cap; i--) {
        dst[pos++] = h[(v >> (i * 4)) & 0xF];
    }
    return pos;
}

u32 pci_snapshot_text(char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    usize pos = 0;
    for (u32 i = 0; i < g_dev_count && pos + 80 < max_len; i++) {
        const PciDevice *d = &g_devs[i];
        pos = p_str(buf, pos, max_len, "  ");
        pos = p_hex(buf, pos, max_len, d->bus, 2);
        pos = p_str(buf, pos, max_len, ":");
        pos = p_hex(buf, pos, max_len, d->dev, 2);
        pos = p_str(buf, pos, max_len, ".");
        pos = p_hex(buf, pos, max_len, d->func, 1);
        pos = p_str(buf, pos, max_len, "  ");
        pos = p_hex(buf, pos, max_len, d->vendor_id, 4);
        pos = p_str(buf, pos, max_len, ":");
        pos = p_hex(buf, pos, max_len, d->device_id, 4);
        pos = p_str(buf, pos, max_len, "  ");
        pos = p_str(buf, pos, max_len, pci_class_name(d->class_code, d->subclass, d->prog_if));
        if (d->bar[0]) {
            pos = p_str(buf, pos, max_len, " bar0=0x");
            int w = (d->bar[0] > 0xFFFFFFFFULL) ? 12 : 8;
            pos = p_hex(buf, pos, max_len, d->bar[0], w);
        }
        if (d->has_msi) pos = p_str(buf, pos, max_len, " [MSI]");
        if (d->has_msix) pos = p_str(buf, pos, max_len, " [MSI-X]");
        pos = p_str(buf, pos, max_len, "\n");
    }
    buf[pos] = 0;
    return (u32)pos;
}
