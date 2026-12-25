#include "acpi.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "lib/string.h"
#include "console/kprintf.h"

typedef struct {
    char signature[8];
    u8   checksum;
    char oem_id[6];
    u8   revision;
    u32  rsdt_addr;
    u32  length;
    u64  xsdt_addr;
    u8   ext_checksum;
    u8   reserved[3];
} PACKED Rsdp;

typedef struct {
    char signature[4];
    u32  length;
    u8   revision;
    u8   checksum;
    char oem_id[6];
    char oem_table_id[8];
    u32  oem_revision;
    u32  creator_id;
    u32  creator_revision;
} PACKED SdtHeader;

typedef struct {
    SdtHeader hdr;
    u32 lapic_addr;
    u32 flags;
} PACKED MadtHeader;

typedef struct {
    u8 type;
    u8 length;
} PACKED MadtEntryHdr;

typedef struct {
    MadtEntryHdr hdr;
    u8  acpi_cpu_id;
    u8  apic_id;
    u32 flags;
} PACKED MadtLapic;

typedef struct {
    MadtEntryHdr hdr;
    u8  ioapic_id;
    u8  reserved;
    u32 ioapic_addr;
    u32 gsi_base;
} PACKED MadtIoApic;

typedef struct {
    MadtEntryHdr hdr;
    u8  bus;
    u8  source;
    u32 gsi;
    u16 flags;
} PACKED MadtIso;

typedef struct {
    MadtEntryHdr hdr;
    u16 reserved;
    u64 lapic_addr;
} PACKED MadtLapicOverride;

typedef struct {
    MadtEntryHdr hdr;
    u16 reserved;
    u32 x2apic_id;
    u32 flags;
    u32 acpi_uid;
} PACKED MadtX2Apic;

typedef struct {
    u8  address_space_id;
    u8  register_bit_width;
    u8  register_bit_offset;
    u8  access_size;
    u64 address;
} PACKED AcpiGas;

typedef struct {
    SdtHeader hdr;
    u32 event_timer_block_id;
    AcpiGas base_addr;
    u8  hpet_number;
    u16 min_clock_tick;
    u8  page_protection;
} PACKED HpetTable;

typedef struct {
    u64 base_addr;
    u16 segment;
    u8  start_bus;
    u8  end_bus;
    u32 reserved;
} PACKED McfgEntryRaw;

typedef struct {
    SdtHeader hdr;
    u32 firmware_ctrl;
    u32 dsdt;
    u8  reserved0;
    u8  preferred_pm_profile;
    u16 sci_int;
    u32 smi_cmd;
    u8  acpi_enable;
    u8  acpi_disable;
    u8  s4bios_req;
    u8  pstate_cnt;
    u32 pm1a_evt_blk;
    u32 pm1b_evt_blk;
    u32 pm1a_cnt_blk;
    u32 pm1b_cnt_blk;
    u32 pm2_cnt_blk;
    u32 pm_tmr_blk;
    u32 gpe0_blk;
    u32 gpe1_blk;
    u8  pm1_evt_len;
    u8  pm1_cnt_len;
    u8  pm2_cnt_len;
    u8  pm_tmr_len;
    u8  gpe0_len;
    u8  gpe1_len;
    u8  gpe1_base;
    u8  cst_cnt;
    u16 p_lvl2_lat;
    u16 p_lvl3_lat;
    u16 flush_size;
    u16 flush_stride;
    u8  duty_offset;
    u8  duty_width;
    u8  day_alarm;
    u8  mon_alarm;
    u8  century;
    u16 iapc_boot_arch;
    u8  reserved1;
    u32 flags;
    AcpiGas reset_reg;           /* 116 */
    u8      reset_value;         /* 128 */
    u16     arm_boot_arch;       /* 129 */
    u8      fadt_minor_version;  /* 131 */
    u64     x_firmware_ctrl;     /* 132 */
    u64     x_dsdt;              /* 140 */
    AcpiGas x_pm1a_evt_blk;      /* 148 */
    AcpiGas x_pm1b_evt_blk;      /* 160 */
    AcpiGas x_pm1a_cnt_blk;      /* 172 */
    AcpiGas x_pm1b_cnt_blk;      /* 184 */
    AcpiGas x_pm2_cnt_blk;       /* 196 */
    AcpiGas x_pm_tmr_blk;        /* 208 */
    AcpiGas x_gpe0_blk;          /* 220 */
    AcpiGas x_gpe1_blk;          /* 232 */
    AcpiGas sleep_control_reg;   /* 244 */
    AcpiGas sleep_status_reg;    /* 256 */
} PACKED FadtTable;

STATIC_ASSERT(__builtin_offsetof(FadtTable, reset_reg) == 116, "FADT reset_reg offset");
STATIC_ASSERT(__builtin_offsetof(FadtTable, x_dsdt) == 140, "FADT x_dsdt offset");
STATIC_ASSERT(__builtin_offsetof(FadtTable, x_pm1a_cnt_blk) == 172, "FADT x_pm1a_cnt_blk offset");
STATIC_ASSERT(__builtin_offsetof(FadtTable, sleep_control_reg) == 244, "FADT sleep_control_reg offset");

static AcpiInfo g_acpi;

static bool checksum_ok(const void *ptr, usize len) {
    const u8 *b = (const u8 *)ptr;
    u8 sum = 0;
    for (usize i = 0; i < len; i++) sum += b[i];
    return sum == 0;
}

static void parse_madt(const SdtHeader *hdr) {
    if (hdr->length < sizeof(MadtHeader)) return;
    const MadtHeader *madt = (const MadtHeader *)hdr;
    g_acpi.lapic_phys = madt->lapic_addr;
    g_acpi.has_legacy_pic = (madt->flags & 1U) != 0;

    u32 off = sizeof(MadtHeader);
    const u8 *base = (const u8 *)hdr;
    while (off + sizeof(MadtEntryHdr) <= hdr->length) {
        const MadtEntryHdr *e = (const MadtEntryHdr *)(base + off);
        if (e->length < sizeof(MadtEntryHdr) || off + e->length > hdr->length) break;

        switch (e->type) {
        case 0: { /* Processor Local APIC */
            const MadtLapic *la = (const MadtLapic *)e;
            bool usable = (la->flags & 1U) || (la->flags & 2U);
            if (usable && g_acpi.cpu_count < MAX_CPUS) {
                AcpiCpu *c = &g_acpi.cpus[g_acpi.cpu_count++];
                c->acpi_id = la->acpi_cpu_id;
                c->apic_id = la->apic_id;
                c->enabled = true;
                c->is_x2apic = false;
            }
            break;
        }
        case 1: { /* I/O APIC */
            const MadtIoApic *io = (const MadtIoApic *)e;
            if (g_acpi.ioapic_count < MAX_IOAPICS) {
                AcpiIoApic *d = &g_acpi.ioapics[g_acpi.ioapic_count++];
                d->id = io->ioapic_id;
                d->phys_addr = io->ioapic_addr;
                d->gsi_base = io->gsi_base;
            }
            break;
        }
        case 2: { /* Interrupt Source Override */
            const MadtIso *iso = (const MadtIso *)e;
            if (g_acpi.iso_count < MAX_ISOS) {
                AcpiIso *d = &g_acpi.isos[g_acpi.iso_count++];
                d->bus = iso->bus;
                d->source_irq = iso->source;
                d->gsi = iso->gsi;
                d->flags = iso->flags;
            }
            break;
        }
        case 5: { /* 64-bit Local APIC address override */
            const MadtLapicOverride *ov = (const MadtLapicOverride *)e;
            g_acpi.lapic_phys = ov->lapic_addr;
            break;
        }
        case 9: { /* Processor Local x2APIC */
            const MadtX2Apic *xa = (const MadtX2Apic *)e;
            bool usable = (xa->flags & 1U) || (xa->flags & 2U);
            if (usable && g_acpi.cpu_count < MAX_CPUS) {
                AcpiCpu *c = &g_acpi.cpus[g_acpi.cpu_count++];
                c->acpi_id = xa->acpi_uid;
                c->apic_id = xa->x2apic_id;
                c->enabled = true;
                c->is_x2apic = true;
            }
            break;
        }
        default:
            break;
        }
        off += e->length;
    }
}

static void parse_hpet(const SdtHeader *hdr) {
    if (hdr->length < sizeof(HpetTable)) return;
    const HpetTable *h = (const HpetTable *)hdr;
    if (h->base_addr.address_space_id == 0 && h->base_addr.address != 0) {
        g_acpi.has_hpet = true;
        g_acpi.hpet_phys = h->base_addr.address;
        g_acpi.hpet_event_timer_block_id = h->event_timer_block_id;
        g_acpi.hpet_min_tick = h->min_clock_tick;
    }
}

static void parse_mcfg(const SdtHeader *hdr) {
    if (hdr->length < sizeof(SdtHeader) + 8) return;
    u32 entries_bytes = hdr->length - (sizeof(SdtHeader) + 8);
    u32 count = entries_bytes / sizeof(McfgEntryRaw);
    const McfgEntryRaw *raw = (const McfgEntryRaw *)((const u8 *)hdr + sizeof(SdtHeader) + 8);
    for (u32 i = 0; i < count && g_acpi.mcfg_count < MAX_MCFG; i++) {
        AcpiMcfgEntry *m = &g_acpi.mcfg[g_acpi.mcfg_count++];
        m->base_addr = raw[i].base_addr;
        m->segment = raw[i].segment;
        m->start_bus = raw[i].start_bus;
        m->end_bus = raw[i].end_bus;
    }
}

static bool decode_aml_int(const u8 *b, u32 len, u32 *pos, u8 *out) {
    u32 i = *pos;
    if (i >= len) return false;
    u8 op = b[i++];
    if (op == 0x00) {
        *out = 0;
    } else if (op == 0x01) {
        *out = 1;
    } else if (op == 0x0A) {
        if (i + 1 > len) return false;
        *out = b[i];
        i += 1;
    } else if (op == 0x0B) {
        if (i + 2 > len) return false;
        *out = b[i];
        i += 2;
    } else if (op == 0x0C) {
        if (i + 4 > len) return false;
        *out = b[i];
        i += 4;
    } else {
        return false;
    }
    *pos = i;
    return true;
}

static bool skip_aml_pkg_length(const u8 *b, u32 len, u32 *pos) {
    if (*pos >= len) return false;
    u8 lead = b[*pos];
    u32 extra = (lead >> 6) & 0x3U;
    if (*pos + 1 + extra > len) return false;
    *pos += 1 + extra;
    return true;
}

static void parse_dsdt_s5(u64 dsdt_phys) {
    if (dsdt_phys == 0) return;
    const SdtHeader *dsdt = NULL;
    if (dsdt_phys < 0x100000000ULL) {
        dsdt = (const SdtHeader *)phys_to_virt(dsdt_phys);
    } else {
        const SdtHeader *hdr_tmp = (const SdtHeader *)vmm_map_mmio(dsdt_phys, sizeof(SdtHeader));
        if (memcmp(hdr_tmp->signature, "DSDT", 4) != 0 || hdr_tmp->length < sizeof(SdtHeader)) return;
        dsdt = (const SdtHeader *)vmm_map_mmio(dsdt_phys, hdr_tmp->length);
    }
    if (memcmp(dsdt->signature, "DSDT", 4) != 0 || dsdt->length <= sizeof(SdtHeader) || dsdt->length > 0x100000) {
        return;
    }

    const u8 *aml = (const u8 *)dsdt + sizeof(SdtHeader);
    u32 aml_len = dsdt->length - (u32)sizeof(SdtHeader);

    for (u32 i = 1; i + 5 < aml_len; i++) {
        if (memcmp(aml + i, "_S5_", 4) != 0) continue;
        u8 prev = aml[i - 1];
        if (prev != 0x08 && prev != '\\' && prev != '^') continue;
        u32 p = i + 4;
        if (p >= aml_len || aml[p] != 0x12) continue; /* PackageOp */
        p++;
        if (!skip_aml_pkg_length(aml, aml_len, &p)) continue;
        if (p >= aml_len) continue;
        u8 num_elem = aml[p++];
        if (num_elem < 2) continue;
        u8 typa = 0, typb = 0;
        if (!decode_aml_int(aml, aml_len, &p, &typa)) continue;
        if (!decode_aml_int(aml, aml_len, &p, &typb)) continue;
        g_acpi.s5_typa = typa & 0x07U;
        g_acpi.s5_typb = typb & 0x07U;
        g_acpi.has_s5 = true;
        return;
    }
}

static void parse_fadt(const SdtHeader *hdr) {
    if (hdr->length < 116) return;
    const FadtTable *f = (const FadtTable *)hdr;
    g_acpi.has_fadt = true;
    g_acpi.smi_cmd = f->smi_cmd;
    g_acpi.acpi_enable = f->acpi_enable;
    g_acpi.hw_reduced = (f->flags & (1U << 20)) != 0;
    g_acpi.pm1a_cnt_blk = f->pm1a_cnt_blk;
    /* IAPC_BOOT_ARCH bit 1 = 8042 present (valid on ACPI rev >= 2) */
    g_acpi.has_8042 = (hdr->revision >= 2) ? ((f->iapc_boot_arch & (1U << 1)) != 0) : true;

    if (hdr->length >= 196 && f->x_pm1a_cnt_blk.address != 0) {
        g_acpi.pm1a_cnt_addr = f->x_pm1a_cnt_blk.address;
        g_acpi.pm1a_cnt_mmio = (f->x_pm1a_cnt_blk.address_space_id == 0);
    } else if (f->pm1a_cnt_blk != 0) {
        g_acpi.pm1a_cnt_addr = f->pm1a_cnt_blk;
        g_acpi.pm1a_cnt_mmio = false;
    }
    if (g_acpi.pm1a_cnt_mmio && g_acpi.pm1a_cnt_addr != 0) {
        g_acpi.pm1a_mmio = (volatile u8 *)vmm_map_mmio(g_acpi.pm1a_cnt_addr, 4);
    }

    if (hdr->length >= 196 && f->x_pm1b_cnt_blk.address != 0) {
        g_acpi.pm1b_cnt_addr = f->x_pm1b_cnt_blk.address;
        g_acpi.pm1b_cnt_mmio = (f->x_pm1b_cnt_blk.address_space_id == 0);
    } else if (f->pm1b_cnt_blk != 0) {
        g_acpi.pm1b_cnt_addr = f->pm1b_cnt_blk;
        g_acpi.pm1b_cnt_mmio = false;
    }
    if (g_acpi.pm1b_cnt_mmio && g_acpi.pm1b_cnt_addr != 0) {
        g_acpi.pm1b_mmio = (volatile u8 *)vmm_map_mmio(g_acpi.pm1b_cnt_addr, 4);
    }

    if (hdr->length >= 129 && (f->flags & (1U << 10))) { /* RESET_REG_SUP */
        g_acpi.has_reset_reg = true;
        g_acpi.reset_addr_space = f->reset_reg.address_space_id;
        g_acpi.reset_addr = f->reset_reg.address;
        g_acpi.reset_value = f->reset_value;
        if (g_acpi.reset_addr_space == 0 && g_acpi.reset_addr != 0) {
            g_acpi.reset_mmio = (volatile u8 *)vmm_map_mmio(g_acpi.reset_addr, 4);
        }
    }

    if (hdr->length >= 256 && f->sleep_control_reg.address != 0) {
        g_acpi.has_sleep_ctrl = true;
        g_acpi.sleep_ctrl_space = f->sleep_control_reg.address_space_id;
        g_acpi.sleep_ctrl_addr = f->sleep_control_reg.address;
        if (g_acpi.sleep_ctrl_space == 0) {
            g_acpi.sleep_ctrl_mmio = (volatile u8 *)vmm_map_mmio(g_acpi.sleep_ctrl_addr, 4);
        }
    }

    u64 dsdt_phys = (hdr->length >= 148 && f->x_dsdt != 0) ? f->x_dsdt : (u64)f->dsdt;
    parse_dsdt_s5(dsdt_phys);
}

static void inspect_table(u64 phys) {
    if (phys == 0) return;
    const SdtHeader *hdr = (const SdtHeader *)phys_to_virt(phys);
    if (hdr->length < sizeof(SdtHeader) || hdr->length > 0x100000) return;
    if (!checksum_ok(hdr, hdr->length)) {
        kprintf("[ACPI] warning: bad checksum on %.4s\n", hdr->signature);
        return;
    }
    if (memcmp(hdr->signature, "APIC", 4) == 0) {
        parse_madt(hdr);
    } else if (memcmp(hdr->signature, "HPET", 4) == 0) {
        parse_hpet(hdr);
    } else if (memcmp(hdr->signature, "MCFG", 4) == 0) {
        parse_mcfg(hdr);
    } else if (memcmp(hdr->signature, "FACP", 4) == 0) {
        parse_fadt(hdr);
    }
}

void acpi_init(u64 rsdp_phys) {
    memset(&g_acpi, 0, sizeof(g_acpi));
    if (rsdp_phys == 0) {
        kprintf("[ACPI] No RSDP provided by bootloader\n");
        return;
    }

    const Rsdp *rsdp = (const Rsdp *)phys_to_virt(rsdp_phys);
    if (memcmp(rsdp->signature, "RSD PTR ", 8) != 0) {
        kprintf("[ACPI] Invalid RSDP signature\n");
        return;
    }
    if (!checksum_ok(rsdp, 20)) {
        kprintf("[ACPI] Invalid RSDP v1 checksum\n");
        return;
    }

    g_acpi.valid = true;
    g_acpi.lapic_phys = 0xFEE00000ULL;

    if (rsdp->revision >= 2 && rsdp->xsdt_addr != 0 && checksum_ok(rsdp, rsdp->length)) {
        const SdtHeader *xsdt = (const SdtHeader *)phys_to_virt(rsdp->xsdt_addr);
        if (memcmp(xsdt->signature, "XSDT", 4) == 0 && checksum_ok(xsdt, xsdt->length)) {
            u32 count = (xsdt->length - sizeof(SdtHeader)) / 8;
            const u64 *ptrs = (const u64 *)((const u8 *)xsdt + sizeof(SdtHeader));
            for (u32 i = 0; i < count; i++) inspect_table(ptrs[i]);
            return;
        }
    }

    if (rsdp->rsdt_addr != 0) {
        const SdtHeader *rsdt = (const SdtHeader *)phys_to_virt(rsdp->rsdt_addr);
        if (memcmp(rsdt->signature, "RSDT", 4) == 0 && checksum_ok(rsdt, rsdt->length)) {
            u32 count = (rsdt->length - sizeof(SdtHeader)) / 4;
            const u32 *ptrs = (const u32 *)((const u8 *)rsdt + sizeof(SdtHeader));
            for (u32 i = 0; i < count; i++) inspect_table(ptrs[i]);
        }
    }
}

const AcpiInfo *acpi_info(void) {
    return &g_acpi;
}
