#include "acpi.h"
#include <olive/syscall.h>
#include "arch/x86_64/cpu.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "time/timer.h"
#include "sync/spinlock.h"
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
static Spinlock g_ec_lock = SPINLOCK_INIT;

typedef struct {
    SdtHeader hdr;
    AcpiGas   ec_control;
    AcpiGas   ec_data;
    u32       uid;
    u8        gpe_bit;
} PACKED EcdtTable;

static bool checksum_ok(const void *ptr, usize len) {
    const u8 *b = (const u8 *)ptr;
    u8 sum = 0;
    for (usize i = 0; i < len; i++) sum += b[i];
    return sum == 0;
}

static void copy_fixed_str(char *dst, usize cap, const char *src, usize n) {
    usize p = 0;
    for (usize i = 0; i < n && p + 1 < cap; i++) {
        char c = src[i];
        dst[p++] = (c >= 0x20 && c < 0x7F) ? c : ' ';
    }
    while (p > 0 && dst[p - 1] == ' ') p--;
    dst[p] = 0;
}

static const u8 *acpi_map_table_ro(u64 phys, usize len) {
    if (phys == 0 || len == 0) return NULL;
    if (phys < 0x100000000ULL && len <= 0x100000000ULL - phys) {
        return (const u8 *)phys_to_virt(phys);
    }
    return (const u8 *)vmm_map_mmio(phys, len);
}

static void record_table(const SdtHeader *hdr, u64 phys, bool csum_ok, bool is_dsdt) {
    if (!hdr || g_acpi.table_count >= OLIVE_ACPI_MAX_TABLES) return;
    /* Deduplicate identical physical addresses */
    for (u32 i = 0; i < g_acpi.table_count; i++) {
        if (g_acpi.tables[i].phys_addr == phys) return;
    }
    AcpiTableEntry *e = &g_acpi.tables[g_acpi.table_count++];
    memset(e, 0, sizeof(*e));
    memcpy(e->signature, hdr->signature, 4);
    e->signature[4] = 0;
    copy_fixed_str(e->oem_id, sizeof(e->oem_id), hdr->oem_id, 6);
    copy_fixed_str(e->oem_table_id, sizeof(e->oem_table_id), hdr->oem_table_id, 8);
    e->revision = hdr->revision;
    e->checksum_ok = csum_ok ? 1 : 0;
    e->is_dsdt = is_dsdt ? 1 : 0;
    e->oem_revision = hdr->oem_revision;
    e->length = hdr->length;
    e->phys_addr = phys;
    e->virt = (const u8 *)hdr;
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
            if (e->length < sizeof(MadtLapic)) break;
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
            if (e->length < sizeof(MadtIoApic)) break;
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
            if (e->length < sizeof(MadtIso)) break;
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
            if (e->length < sizeof(MadtLapicOverride)) break;
            const MadtLapicOverride *ov = (const MadtLapicOverride *)e;
            g_acpi.lapic_phys = ov->lapic_addr;
            break;
        }
        case 9: { /* Processor Local x2APIC */
            if (e->length < sizeof(MadtX2Apic)) break;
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

static void scan_aml_for_ec(const u8 *aml, u32 aml_len) {
    if (!aml || aml_len < 7) return;
    static const u8 eisa_pnp0c09[4] = { 0x41, 0xD0, 0x0C, 0x09 };
    for (u32 i = 0; i + 7 <= aml_len; i++) {
        bool match = (memcmp(aml + i, eisa_pnp0c09, 4) == 0) ||
                     (memcmp(aml + i, "PNP0C09", 7) == 0);
        if (!match) continue;
        g_acpi.dsdt_has_ec = true;
        /* Scan the following ~256 bytes for two ACPI I/O Port Descriptors (0x47) */
        u32 limit = i + 256;
        if (limit > aml_len) limit = aml_len;
        u16 ports[2] = { 0, 0 };
        u32 nports = 0;
        for (u32 j = i + 4; j + 8 <= limit && nports < 2; j++) {
            if (aml[j] == 0x47 && (aml[j + 1] == 0x00 || aml[j + 1] == 0x01)) {
                u16 min_p = (u16)aml[j + 2] | ((u16)aml[j + 3] << 8);
                u16 max_p = (u16)aml[j + 4] | ((u16)aml[j + 5] << 8);
                u8  len_p = aml[j + 7];
                if (min_p == max_p && len_p == 1 && min_p >= 0x20 && min_p <= 0x3FF) {
                    ports[nports++] = min_p;
                    j += 7;
                }
            }
        }
        if (nports == 2 && ports[0] != ports[1]) {
            g_acpi.dsdt_ec_data_port = ports[0];
            g_acpi.dsdt_ec_cmd_port = ports[1];
        }
        return;
    }
}

static void parse_dsdt_s5(u64 dsdt_phys) {
    if (dsdt_phys == 0) return;
    const SdtHeader *hdr_tmp = (const SdtHeader *)acpi_map_table_ro(dsdt_phys, sizeof(SdtHeader));
    if (!hdr_tmp || memcmp(hdr_tmp->signature, "DSDT", 4) != 0 ||
        hdr_tmp->length < sizeof(SdtHeader) || hdr_tmp->length > OLIVE_ACPI_MAX_TABLE_READ) {
        return;
    }
    const SdtHeader *dsdt = (const SdtHeader *)acpi_map_table_ro(dsdt_phys, hdr_tmp->length);
    if (!dsdt) return;
    g_acpi.has_dsdt = true;
    record_table(dsdt, dsdt_phys, checksum_ok(dsdt, dsdt->length), true);

    const u8 *aml = (const u8 *)dsdt + sizeof(SdtHeader);
    u32 aml_len = dsdt->length - (u32)sizeof(SdtHeader);
    scan_aml_for_ec(aml, aml_len);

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

static void parse_ecdt(const SdtHeader *hdr) {
    if (hdr->length < sizeof(EcdtTable)) return;
    const EcdtTable *ec = (const EcdtTable *)hdr;
    if (ec->ec_control.address_space_id == 1 && ec->ec_data.address_space_id == 1 &&
        ec->ec_control.address != 0 && ec->ec_data.address != 0 &&
        ec->ec_control.address <= 0xFFFFULL && ec->ec_data.address <= 0xFFFFULL) {
        g_acpi.has_ecdt = true;
        g_acpi.ec_present = true;
        g_acpi.ec_cmd_port = (u16)ec->ec_control.address;
        g_acpi.ec_data_port = (u16)ec->ec_data.address;
    }
}

static void parse_fadt(const SdtHeader *hdr) {
    if (hdr->length < 116) return;
    const FadtTable *f = (const FadtTable *)hdr;
    g_acpi.has_fadt = true;
    g_acpi.preferred_pm_profile = f->preferred_pm_profile;
    g_acpi.sci_int = f->sci_int;
    g_acpi.smi_cmd = f->smi_cmd;
    g_acpi.acpi_enable = f->acpi_enable;
    g_acpi.pm1_evt_len = f->pm1_evt_len ? f->pm1_evt_len : 4;
    g_acpi.hw_reduced = (f->flags & (1U << 20)) != 0;
    g_acpi.pm_tmr_32 = (f->flags & (1U << 8)) != 0;
    g_acpi.pm1a_cnt_blk = f->pm1a_cnt_blk;
    /* IAPC_BOOT_ARCH bit 1 = 8042 present (valid on ACPI rev >= 2) */
    g_acpi.has_8042 = (hdr->revision >= 2) ? ((f->iapc_boot_arch & (1U << 1)) != 0) : true;

    if (hdr->length >= 160 && f->x_pm1a_evt_blk.address != 0) {
        g_acpi.pm1a_evt_addr = f->x_pm1a_evt_blk.address;
        g_acpi.pm1a_evt_mmio = (f->x_pm1a_evt_blk.address_space_id == 0);
    } else if (f->pm1a_evt_blk != 0) {
        g_acpi.pm1a_evt_addr = f->pm1a_evt_blk;
        g_acpi.pm1a_evt_mmio = false;
    }
    if (g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_addr != 0) {
        g_acpi.pm1a_evt_ptr = (volatile u8 *)vmm_map_mmio(g_acpi.pm1a_evt_addr, 8);
    }

    if (hdr->length >= 220 && f->x_pm_tmr_blk.address != 0) {
        g_acpi.pm_tmr_addr = f->x_pm_tmr_blk.address;
        g_acpi.pm_tmr_mmio = (f->x_pm_tmr_blk.address_space_id == 0);
    } else if (f->pm_tmr_blk != 0) {
        g_acpi.pm_tmr_addr = f->pm_tmr_blk;
        g_acpi.pm_tmr_mmio = false;
    }
    if (g_acpi.pm_tmr_mmio && g_acpi.pm_tmr_addr != 0) {
        g_acpi.pm_tmr_ptr = (volatile u8 *)vmm_map_mmio(g_acpi.pm_tmr_addr, 4);
    }

    if (hdr->length >= 184 && f->x_pm1a_cnt_blk.address != 0) {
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
    const SdtHeader *hdr_tmp = (const SdtHeader *)acpi_map_table_ro(phys, sizeof(SdtHeader));
    if (!hdr_tmp || hdr_tmp->length < sizeof(SdtHeader) || hdr_tmp->length > OLIVE_ACPI_MAX_TABLE_READ) return;
    const SdtHeader *hdr = (const SdtHeader *)acpi_map_table_ro(phys, hdr_tmp->length);
    if (!hdr) return;
    bool ok = checksum_ok(hdr, hdr->length);
    record_table(hdr, phys, ok, false);
    if (!ok) {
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
    } else if (memcmp(hdr->signature, "ECDT", 4) == 0) {
        parse_ecdt(hdr);
    } else if (memcmp(hdr->signature, "SSDT", 4) == 0 && hdr->length > sizeof(SdtHeader)) {
        scan_aml_for_ec((const u8 *)hdr + sizeof(SdtHeader), hdr->length - (u32)sizeof(SdtHeader));
    }
}

/* ==================== AML EC MMIO Discovery (PECM / RAMB / ECW1) ==================== */

#define AML_MAX_NAME_CONSTS 64U
#define AML_MAX_BAT_CANDS   16U

typedef struct {
    char seg[5];
    u64  val;
} AmlNameConst;

typedef struct {
    char seg[5];
    u32  hits;
} AmlBatCand;

typedef struct {
    bool found_ramb;
    char idx_seg[5];
    char dat_seg[5];
    u32  ramb_off;

    bool found_pecm_field;
    char pecm_reg[5];
    u32  eind_off;
    u32  edat_off;

    bool found_pecm_opreg;
    u8   pecm_space;
    u64  pecm_addr;

    bool ramb_valid;
    u32  ramb_val;

    bool found_bat_opreg;
    char bat_reg[5];
    u32  bat_hits;
    bool bat_phys_ok;
    u64  bat_phys;
    u32  bat_len;
} AcpiEcMmioDesc;

static bool aml_is_name_lead(u8 b) {
    return (b >= 'A' && b <= 'Z') || b == '_';
}

static bool aml_is_name_char(u8 b) {
    return (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '_';
}

static bool aml_read_pkg_len(const u8 *aml, u32 len, u32 *pos, u32 *out_len) {
    u32 p = *pos;
    if (p >= len) return false;
    u8 lead = aml[p++];
    u32 extra = (lead >> 6) & 0x03U;
    if (extra == 0) {
        *out_len = lead & 0x3FU;
        *pos = p;
        return true;
    }
    if (p + extra > len) return false;
    u32 v = lead & 0x0FU;
    for (u32 k = 0; k < extra; k++) {
        v |= (u32)aml[p++] << (4U + k * 8U);
    }
    *out_len = v;
    *pos = p;
    return true;
}

static bool aml_read_name_seg(const u8 *aml, u32 len, u32 *pos, char out5[5]) {
    u32 p = *pos;
    if (p + 4 > len) return false;
    if (!aml_is_name_lead(aml[p])) return false;
    for (u32 k = 1; k < 4; k++) {
        if (!aml_is_name_char(aml[p + k])) return false;
    }
    out5[0] = (char)aml[p];
    out5[1] = (char)aml[p + 1];
    out5[2] = (char)aml[p + 2];
    out5[3] = (char)aml[p + 3];
    out5[4] = 0;
    *pos = p + 4;
    return true;
}

static bool aml_read_name_string(const u8 *aml, u32 len, u32 *pos, char last_seg[5]) {
    u32 p = *pos;
    if (p >= len) return false;
    while (p < len && (aml[p] == '\\' || aml[p] == '^')) p++;
    if (p >= len) return false;
    u8 b = aml[p];
    if (b == 0x00) { /* NullName */
        last_seg[0] = 0;
        *pos = p + 1;
        return true;
    }
    if (b == 0x2E) { /* DualNamePrefix */
        p++;
        char tmp[5];
        if (!aml_read_name_seg(aml, len, &p, tmp)) return false;
        if (!aml_read_name_seg(aml, len, &p, last_seg)) return false;
        *pos = p;
        return true;
    }
    if (b == 0x2F) { /* MultiNamePrefix */
        p++;
        if (p >= len) return false;
        u8 cnt = aml[p++];
        if (cnt == 0 || cnt > 64) return false;
        for (u8 k = 0; k < cnt; k++) {
            if (!aml_read_name_seg(aml, len, &p, last_seg)) return false;
        }
        *pos = p;
        return true;
    }
    if (!aml_read_name_seg(aml, len, &p, last_seg)) return false;
    *pos = p;
    return true;
}

static bool aml_read_int_const(const u8 *aml, u32 len, u32 *pos, u64 *out_val) {
    u32 p = *pos;
    if (p >= len) return false;
    u8 op = aml[p++];
    if (op == 0x00) { *out_val = 0; *pos = p; return true; }
    if (op == 0x01) { *out_val = 1; *pos = p; return true; }
    if (op == 0xFF) { *out_val = ~0ULL; *pos = p; return true; }
    if (op == 0x0A) {
        if (p + 1 > len) return false;
        *out_val = aml[p];
        *pos = p + 1;
        return true;
    }
    if (op == 0x0B) {
        if (p + 2 > len) return false;
        *out_val = (u64)aml[p] | ((u64)aml[p + 1] << 8);
        *pos = p + 2;
        return true;
    }
    if (op == 0x0C) {
        if (p + 4 > len) return false;
        *out_val = (u64)aml[p] | ((u64)aml[p + 1] << 8) |
                   ((u64)aml[p + 2] << 16) | ((u64)aml[p + 3] << 24);
        *pos = p + 4;
        return true;
    }
    if (op == 0x0E) {
        if (p + 8 > len) return false;
        u64 v = 0;
        for (u32 k = 0; k < 8; k++) v |= (u64)aml[p + k] << (k * 8U);
        *out_val = v;
        *pos = p + 8;
        return true;
    }
    return false;
}

static bool aml_skip_target(const u8 *aml, u32 len, u32 *pos) {
    u32 p = *pos;
    if (p >= len) return false;
    u8 b = aml[p];
    if (b == 0x00) { /* NullName */
        *pos = p + 1;
        return true;
    }
    if (b >= 0x60 && b <= 0x6E) { /* Local0..7 / Arg0..6 */
        *pos = p + 1;
        return true;
    }
    char dummy[5];
    return aml_read_name_string(aml, len, pos, dummy);
}

static bool aml_lookup_const(const AmlNameConst *consts, u32 nconsts, const char seg[5], u64 *out_val) {
    for (u32 i = 0; i < nconsts; i++) {
        if (memcmp(consts[i].seg, seg, 4) == 0) {
            *out_val = consts[i].val;
            return true;
        }
    }
    return false;
}

static void aml_collect_name_consts(const u8 *aml, u32 aml_len, AmlNameConst *consts, u32 *nconsts) {
    for (u32 i = 0; i < aml_len && *nconsts < AML_MAX_NAME_CONSTS; i++) {
        if (aml[i] != 0x08) continue; /* NameOp */
        u32 p = i + 1;
        char seg[5];
        if (!aml_read_name_seg(aml, aml_len, &p, seg)) continue;
        u64 val = 0;
        if (!aml_read_int_const(aml, aml_len, &p, &val)) continue;
        if (aml_lookup_const(consts, *nconsts, seg, &val)) continue;
        /* Re-read val since aml_lookup_const clobbered it only on hit (and we continue on hit) */
        AmlNameConst *c = &consts[(*nconsts)++];
        memcpy(c->seg, seg, 5);
        c->val = val;
    }
}

static bool aml_eval_expr(const u8 *aml, u32 len, u32 *pos,
                          bool ramb_valid, u32 ramb_val,
                          const AmlNameConst *consts, u32 nconsts,
                          u32 depth, u64 *out_val) {
    if (depth > 2 || *pos >= len) return false;
    u32 p = *pos;
    if (aml_read_int_const(aml, len, &p, out_val)) {
        *pos = p;
        return true;
    }
    u8 op = aml[*pos];
    if (op == 0x72) { /* DefAdd ::= AddOp Operand Operand Target */
        p = *pos + 1;
        u64 a = 0, b = 0;
        if (!aml_eval_expr(aml, len, &p, ramb_valid, ramb_val, consts, nconsts, depth + 1, &a)) return false;
        if (!aml_eval_expr(aml, len, &p, ramb_valid, ramb_val, consts, nconsts, depth + 1, &b)) return false;
        if (!aml_skip_target(aml, len, &p)) return false;
        *out_val = a + b;
        *pos = p;
        return true;
    }
    if (op == '\\' || op == '^' || op == 0x2E || op == 0x2F || aml_is_name_lead(op)) {
        p = *pos;
        char seg[5];
        if (!aml_read_name_string(aml, len, &p, seg) || !seg[0]) return false;
        if (memcmp(seg, "RAMB", 4) == 0 && ramb_valid) {
            *out_val = (u64)ramb_val;
            *pos = p;
            return true;
        }
        if (aml_lookup_const(consts, nconsts, seg, out_val)) {
            *pos = p;
            return true;
        }
    }
    return false;
}

static bool aml_is_bat_sig(const char seg[5]) {
    static const char *const k_sigs[] = {
        "B0RC", "B0FC", "B0ST", "B0VL", "EPWS", "B0DC", "B1RC", "B1FC", "RSOC"
    };
    for (usize i = 0; i < sizeof(k_sigs) / sizeof(k_sigs[0]); i++) {
        if (memcmp(seg, k_sigs[i], 4) == 0) return true;
    }
    return false;
}

static void aml_scan_pass1_ramb(const u8 *aml, u32 aml_len, AcpiEcMmioDesc *desc) {
    if (desc->found_ramb) return;
    for (u32 i = 0; i + 2 < aml_len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x86) continue; /* IndexFieldOp */
        u32 p = i + 2, ps = p, pl = 0;
        if (!aml_read_pkg_len(aml, aml_len, &p, &pl) || pl > aml_len - ps) continue;
        u32 fe = ps + pl;
        char idx_seg[5], dat_seg[5];
        if (!aml_read_name_string(aml, fe, &p, idx_seg) || !idx_seg[0]) continue;
        if (!aml_read_name_string(aml, fe, &p, dat_seg) || !dat_seg[0]) continue;
        if (p >= fe) continue;
        p++; /* FieldFlags */
        u32 bit_pos = 0, guard = 0;
        while (p < fe && guard < 1024U) {
            guard++;
            u8 b = aml[p];
            if (b == 0x00) {
                p++;
                u32 skip = 0;
                if (!aml_read_pkg_len(aml, fe, &p, &skip) || skip > 32768U) break;
                bit_pos += skip;
            } else if (b == 0x01) {
                if (p + 3 > fe) break;
                p += 3;
            } else if (b == 0x02) {
                break;
            } else if (b == 0x03) {
                if (p + 4 > fe) break;
                p += 4;
            } else if (aml_is_name_lead(b)) {
                char seg[5];
                u32 blen = 0;
                if (!aml_read_name_seg(aml, fe, &p, seg)) break;
                if (!aml_read_pkg_len(aml, fe, &p, &blen) || blen == 0 || blen > 32768U) break;
                if (memcmp(seg, "RAMB", 4) == 0 && blen == 32U && (bit_pos & 7U) == 0) {
                    u32 off = bit_pos / 8U;
                    if (off <= 0xFCU) {
                        desc->found_ramb = true;
                        memcpy(desc->idx_seg, idx_seg, 5);
                        memcpy(desc->dat_seg, dat_seg, 5);
                        desc->ramb_off = off;
                        return;
                    }
                }
                bit_pos += blen;
            } else {
                break;
            }
        }
    }
}

static void aml_scan_pass2_pecm_field(const u8 *aml, u32 aml_len, AcpiEcMmioDesc *desc) {
    if (!desc->found_ramb || desc->found_pecm_field) return;
    for (u32 i = 0; i + 2 < aml_len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x81) continue; /* FieldOp */
        u32 p = i + 2, ps = p, pl = 0;
        if (!aml_read_pkg_len(aml, aml_len, &p, &pl) || pl > aml_len - ps) continue;
        u32 fe = ps + pl;
        char rseg[5];
        if (!aml_read_name_string(aml, fe, &p, rseg) || !rseg[0]) continue;
        if (p >= fe) continue;
        p++; /* FieldFlags */
        u32 bit_pos = 0, guard = 0;
        bool has_idx = false, has_dat = false;
        u32 idx_off = 0, dat_off = 0;
        while (p < fe && guard < 1024U) {
            guard++;
            u8 b = aml[p];
            if (b == 0x00) {
                p++;
                u32 skip = 0;
                if (!aml_read_pkg_len(aml, fe, &p, &skip) || skip > 32768U) break;
                bit_pos += skip;
            } else if (b == 0x01) {
                if (p + 3 > fe) break;
                p += 3;
            } else if (b == 0x02) {
                break;
            } else if (b == 0x03) {
                if (p + 4 > fe) break;
                p += 4;
            } else if (aml_is_name_lead(b)) {
                char seg[5];
                u32 blen = 0;
                if (!aml_read_name_seg(aml, fe, &p, seg)) break;
                if (!aml_read_pkg_len(aml, fe, &p, &blen) || blen == 0 || blen > 32768U) break;
                if (blen == 8U && (bit_pos & 7U) == 0) {
                    if (memcmp(seg, desc->idx_seg, 4) == 0) {
                        has_idx = true;
                        idx_off = bit_pos / 8U;
                    } else if (memcmp(seg, desc->dat_seg, 4) == 0) {
                        has_dat = true;
                        dat_off = bit_pos / 8U;
                    }
                }
                bit_pos += blen;
            } else {
                break;
            }
        }
        if (has_idx && has_dat && idx_off <= 0xFFU && dat_off <= 0xFFU) {
            desc->found_pecm_field = true;
            memcpy(desc->pecm_reg, rseg, 5);
            desc->eind_off = idx_off;
            desc->edat_off = dat_off;
            return;
        }
    }
}

static void aml_scan_pass3_pecm_opreg(const u8 *aml, u32 aml_len,
                                      const AmlNameConst *consts, u32 nconsts,
                                      AcpiEcMmioDesc *desc) {
    if (!desc->found_pecm_field || desc->found_pecm_opreg) return;
    for (u32 i = 0; i + 2 < aml_len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x80) continue; /* OperationRegionOp */
        u32 p = i + 2;
        char rseg[5];
        if (!aml_read_name_string(aml, aml_len, &p, rseg) || !rseg[0]) continue;
        if (memcmp(rseg, desc->pecm_reg, 4) != 0) continue;
        if (p >= aml_len) continue;
        u8 space = aml[p++];
        if (space != 0x00 && space != 0x01) continue; /* SysMem or SysIO only */
        u64 addr = 0;
        if (!aml_eval_expr(aml, aml_len, &p, false, 0, consts, nconsts, 0, &addr)) continue;
        desc->found_pecm_opreg = true;
        desc->pecm_space = space;
        desc->pecm_addr = addr;
        return;
    }
}

static void aml_scan_bat_cands(const u8 *aml, u32 aml_len, AmlBatCand *cands, u32 *ncands) {
    for (u32 i = 0; i + 2 < aml_len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x81) continue; /* FieldOp */
        u32 p = i + 2, ps = p, pl = 0;
        if (!aml_read_pkg_len(aml, aml_len, &p, &pl) || pl > aml_len - ps) continue;
        u32 fe = ps + pl;
        char rseg[5];
        if (!aml_read_name_string(aml, fe, &p, rseg) || !rseg[0]) continue;
        if (p >= fe) continue;
        p++; /* FieldFlags */
        u32 hits = 0, guard = 0;
        while (p < fe && guard < 1024U) {
            guard++;
            u8 b = aml[p];
            if (b == 0x00) {
                p++;
                u32 skip = 0;
                if (!aml_read_pkg_len(aml, fe, &p, &skip) || skip > 32768U) break;
            } else if (b == 0x01) {
                if (p + 3 > fe) break;
                p += 3;
            } else if (b == 0x02) {
                break;
            } else if (b == 0x03) {
                if (p + 4 > fe) break;
                p += 4;
            } else if (aml_is_name_lead(b)) {
                char seg[5];
                u32 blen = 0;
                if (!aml_read_name_seg(aml, fe, &p, seg)) break;
                if (!aml_read_pkg_len(aml, fe, &p, &blen) || blen == 0 || blen > 32768U) break;
                if (aml_is_bat_sig(seg)) hits++;
            } else {
                break;
            }
        }
        if (hits == 0) continue;
        bool merged = false;
        for (u32 k = 0; k < *ncands; k++) {
            if (memcmp(cands[k].seg, rseg, 4) == 0) {
                cands[k].hits += hits;
                merged = true;
                break;
            }
        }
        if (!merged && *ncands < AML_MAX_BAT_CANDS) {
            memcpy(cands[*ncands].seg, rseg, 5);
            cands[*ncands].hits = hits;
            (*ncands)++;
        }
    }
}

static void aml_scan_pass4_bat_opreg(const u8 *aml, u32 aml_len,
                                     const AmlBatCand *cands, u32 ncands,
                                     const AmlNameConst *consts, u32 nconsts,
                                     AcpiEcMmioDesc *desc) {
    for (u32 i = 0; i + 2 < aml_len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x80) continue; /* OperationRegionOp */
        u32 p = i + 2;
        char rseg[5];
        if (!aml_read_name_string(aml, aml_len, &p, rseg) || !rseg[0]) continue;
        u32 hits = 0;
        for (u32 k = 0; k < ncands; k++) {
            if (memcmp(cands[k].seg, rseg, 4) == 0) {
                hits = cands[k].hits;
                break;
            }
        }
        if (hits < 2) continue;
        if (p >= aml_len) continue;
        u8 space = aml[p++];
        if (space != 0x00) continue; /* SystemMemory only */
        if (desc->found_bat_opreg && hits <= desc->bat_hits) continue;

        u64 phys = 0, rlen = 0x100ULL;
        bool phys_ok = aml_eval_expr(aml, aml_len, &p, desc->ramb_valid, desc->ramb_val,
                                     consts, nconsts, 0, &phys);
        if (phys_ok) {
            u64 tmp_len = 0;
            if (aml_eval_expr(aml, aml_len, &p, desc->ramb_valid, desc->ramb_val,
                              consts, nconsts, 0, &tmp_len) && tmp_len > 0) {
                rlen = tmp_len;
            }
        }
        if (rlen < 0x60ULL) rlen = 0x60ULL;
        if (rlen > 0x1000ULL) rlen = 0x1000ULL;

        desc->found_bat_opreg = true;
        memcpy(desc->bat_reg, rseg, 5);
        desc->bat_hits = hits;
        desc->bat_phys_ok = phys_ok;
        desc->bat_phys = phys;
        desc->bat_len = (u32)rlen;
    }
}

/* Pure AML parse helper (no port I/O or MMIO), also called by acpi_selftest(). */
static void acpi_parse_ec_mmio_aml(const u8 *aml, u32 aml_len, AcpiEcMmioDesc *desc,
                                   bool ramb_valid, u32 sim_ramb) {
    memset(desc, 0, sizeof(*desc));
    desc->pecm_space = 0xFF;
    desc->ramb_valid = ramb_valid;
    desc->ramb_val = sim_ramb;

    AmlNameConst consts[AML_MAX_NAME_CONSTS];
    u32 nconsts = 0;
    aml_collect_name_consts(aml, aml_len, consts, &nconsts);
    aml_scan_pass1_ramb(aml, aml_len, desc);
    aml_scan_pass2_pecm_field(aml, aml_len, desc);
    aml_scan_pass3_pecm_opreg(aml, aml_len, consts, nconsts, desc);

    AmlBatCand cands[AML_MAX_BAT_CANDS];
    u32 ncands = 0;
    aml_scan_bat_cands(aml, aml_len, cands, &ncands);
    aml_scan_pass4_bat_opreg(aml, aml_len, cands, ncands, consts, nconsts, desc);
}

static bool acpi_is_aml_table(const AcpiTableEntry *e) {
    return e && e->virt && e->length > sizeof(SdtHeader) &&
           (e->is_dsdt || memcmp(e->signature, "SSDT", 4) == 0);
}

static void acpi_probe_ec_mmio(void) {
    g_acpi.pecm_space = 0xFF;

    AcpiEcMmioDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.pecm_space = 0xFF;

    AmlNameConst consts[AML_MAX_NAME_CONSTS];
    u32 nconsts = 0;
    for (u32 t = 0; t < g_acpi.table_count; t++) {
        const AcpiTableEntry *e = &g_acpi.tables[t];
        if (!acpi_is_aml_table(e)) continue;
        aml_collect_name_consts(e->virt + sizeof(SdtHeader),
                                e->length - (u32)sizeof(SdtHeader), consts, &nconsts);
    }

    /* Pass 1: IndexField for 32-bit RAMB */
    for (u32 t = 0; t < g_acpi.table_count && !desc.found_ramb; t++) {
        const AcpiTableEntry *e = &g_acpi.tables[t];
        if (!acpi_is_aml_table(e)) continue;
        aml_scan_pass1_ramb(e->virt + sizeof(SdtHeader),
                            e->length - (u32)sizeof(SdtHeader), &desc);
    }

    /* Pass 2: Field defining idx_seg & dat_seg */
    for (u32 t = 0; t < g_acpi.table_count && desc.found_ramb && !desc.found_pecm_field; t++) {
        const AcpiTableEntry *e = &g_acpi.tables[t];
        if (!acpi_is_aml_table(e)) continue;
        aml_scan_pass2_pecm_field(e->virt + sizeof(SdtHeader),
                                  e->length - (u32)sizeof(SdtHeader), &desc);
    }

    /* Pass 3: OperationRegion for pecm_reg + read 32-bit RAMB */
    for (u32 t = 0; t < g_acpi.table_count && desc.found_pecm_field && !desc.found_pecm_opreg; t++) {
        const AcpiTableEntry *e = &g_acpi.tables[t];
        if (!acpi_is_aml_table(e)) continue;
        aml_scan_pass3_pecm_opreg(e->virt + sizeof(SdtHeader),
                                  e->length - (u32)sizeof(SdtHeader),
                                  consts, nconsts, &desc);
    }

    const char *reason = "none";
    if (desc.found_pecm_opreg) {
        g_acpi.pecm_space = desc.pecm_space;
        g_acpi.pecm_addr = desc.pecm_addr;
        u32 max_off = (desc.eind_off > desc.edat_off) ? desc.eind_off : desc.edat_off;
        u32 ramb_val = 0;
        bool read_ok = false;

        u64 flags = spin_lock_irqsave(&g_ec_lock);
        if (desc.pecm_space == 0x01) { /* SystemIO */
            if (desc.pecm_addr > 0 && desc.pecm_addr + max_off <= 0xFFFFULL) {
                for (u32 k = 0; k < 4; k++) {
                    outb((u16)(desc.pecm_addr + desc.eind_off), (u8)(desc.ramb_off + k));
                    u8 b = inb((u16)(desc.pecm_addr + desc.edat_off));
                    ramb_val |= (u32)b << (k * 8U);
                }
                read_ok = true;
            }
        } else if (desc.pecm_space == 0x00) { /* SystemMemory */
            usize plen = (usize)max_off + 1U;
            if (desc.pecm_addr >= 0x100000ULL && desc.pecm_addr < 0x1000000000000ULL &&
                !pmm_overlaps_usable_ram(desc.pecm_addr, plen)) {
                volatile u8 *base = (volatile u8 *)vmm_map_mmio(desc.pecm_addr, plen);
                if (base) {
                    for (u32 k = 0; k < 4; k++) {
                        base[desc.eind_off] = (u8)(desc.ramb_off + k);
                        u8 b = base[desc.edat_off];
                        ramb_val |= (u32)b << (k * 8U);
                    }
                    read_ok = true;
                }
            }
        }
        spin_unlock_irqrestore(&g_ec_lock, flags);

        if (read_ok) {
            desc.ramb_val = ramb_val;
            g_acpi.ramb_val = ramb_val;
            desc.ramb_valid = (ramb_val >= 0x100000U && ramb_val != 0xFFFFFFFFU);
            if (!desc.ramb_valid) reason = "ramb invalid";
        } else {
            reason = "pecm range rejected";
        }
    } else if (desc.found_ramb) {
        reason = "pecm opreg not found";
    }

    /* Pass 4: Battery SystemMemory FieldOp region (e.g. ECW1) */
    AmlBatCand cands[AML_MAX_BAT_CANDS];
    u32 ncands = 0;
    for (u32 t = 0; t < g_acpi.table_count; t++) {
        const AcpiTableEntry *e = &g_acpi.tables[t];
        if (!acpi_is_aml_table(e)) continue;
        aml_scan_bat_cands(e->virt + sizeof(SdtHeader),
                           e->length - (u32)sizeof(SdtHeader), cands, &ncands);
    }
    for (u32 t = 0; t < g_acpi.table_count; t++) {
        const AcpiTableEntry *e = &g_acpi.tables[t];
        if (!acpi_is_aml_table(e)) continue;
        aml_scan_pass4_bat_opreg(e->virt + sizeof(SdtHeader),
                                 e->length - (u32)sizeof(SdtHeader),
                                 cands, ncands, consts, nconsts, &desc);
    }

    if (desc.found_bat_opreg) {
        memcpy(g_acpi.ec_mmio_region, desc.bat_reg, 5);
        g_acpi.ec_mmio_phys = desc.bat_phys_ok ? desc.bat_phys : 0;
        if (!desc.bat_phys_ok) {
            reason = "offset unresolved";
        } else if (desc.bat_phys < 0x100000ULL || desc.bat_phys >= 0x1000000000000ULL) {
            reason = "phys out of bounds";
        } else if (pmm_overlaps_usable_ram(desc.bat_phys, desc.bat_len)) {
            reason = "overlaps usable RAM";
        } else {
            volatile u8 *va = (volatile u8 *)vmm_map_mmio(desc.bat_phys, desc.bat_len);
            if (va) {
                g_acpi.ec_mmio_virt = va;
                g_acpi.ec_mmio_len = (u16)desc.bat_len;
                g_acpi.ec_mmio_present = true;
                reason = "mapped";
            } else {
                reason = "vmm_map_mmio failed";
            }
        }
    }

    if (desc.found_ramb || desc.found_bat_opreg) {
        kprintf("[ACPI] EC MMIO: pecm=%s(sp=%u addr=0x%lx) ramb=0x%x reg=%s phys=0x%lx len=0x%x status=%s\n",
                desc.found_pecm_opreg ? desc.pecm_reg : "-",
                (u32)desc.pecm_space,
                desc.pecm_addr,
                desc.ramb_val,
                desc.found_bat_opreg ? desc.bat_reg : "-",
                desc.bat_phys,
                desc.bat_len,
                reason);
    }
}

static void acpi_finalize_hw(void) {
    /* Discover ACPI EC ports safely if no ECDT table was published.
     * Note: a healthy idle ACPI EC status register reads 0x00 (OBF=0, IBF=0),
     * so accept 0x00 whenever DSDT/SSDT explicitly declared PNP0C09. */
    if (!g_acpi.ec_present) {
        if (g_acpi.dsdt_has_ec) {
            u16 cmd = g_acpi.dsdt_ec_cmd_port ? g_acpi.dsdt_ec_cmd_port : 0x66;
            u16 data = g_acpi.dsdt_ec_data_port ? g_acpi.dsdt_ec_data_port : 0x62;
            u8 st = inb(cmd);
            if (st != 0xFF) {
                g_acpi.ec_present = true;
                g_acpi.ec_cmd_port = cmd;
                g_acpi.ec_data_port = data;
            }
        } else if (!g_acpi.hw_reduced) {
            u8 st = inb(0x66);
            if (st != 0xFF && st != 0x00 && st != 0xFE) {
                g_acpi.ec_present = true;
                g_acpi.ec_cmd_port = 0x66;
                g_acpi.ec_data_port = 0x62;
            }
        }
    }
    /* Probe memory-mapped EC (e.g. ASUS PECM/RAMB/ECW1) across DSDT + SSDTs */
    acpi_probe_ec_mmio();
    /* Clear stale latched power-button status bit once at boot */
    if (g_acpi.pm1a_evt_addr != 0) {
        (void)acpi_clear_pm1_sts((u16)OLIVE_ACPI_PM1_PWRBTN_STS);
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
    g_acpi.rsdp_revision = rsdp->revision;
    copy_fixed_str(g_acpi.rsdp_oem_id, sizeof(g_acpi.rsdp_oem_id), rsdp->oem_id, 6);
    g_acpi.lapic_phys = 0xFEE00000ULL;

    if (rsdp->revision >= 2 && rsdp->xsdt_addr != 0 &&
        rsdp->length >= sizeof(Rsdp) && rsdp->length <= 4096 &&
        checksum_ok(rsdp, rsdp->length)) {
        const SdtHeader *xsdt_tmp = (const SdtHeader *)acpi_map_table_ro(rsdp->xsdt_addr, sizeof(SdtHeader));
        if (xsdt_tmp && memcmp(xsdt_tmp->signature, "XSDT", 4) == 0 &&
            xsdt_tmp->length >= sizeof(SdtHeader) && xsdt_tmp->length <= 0x100000) {
            const SdtHeader *xsdt = (const SdtHeader *)acpi_map_table_ro(rsdp->xsdt_addr, xsdt_tmp->length);
            if (xsdt && checksum_ok(xsdt, xsdt->length)) {
                g_acpi.used_xsdt = true;
                u32 count = (xsdt->length - (u32)sizeof(SdtHeader)) / 8;
                const u64 *ptrs = (const u64 *)((const u8 *)xsdt + sizeof(SdtHeader));
                for (u32 i = 0; i < count; i++) inspect_table(ptrs[i]);
                acpi_finalize_hw();
                return;
            }
        }
    }

    if (rsdp->rsdt_addr != 0) {
        const SdtHeader *rsdt_tmp = (const SdtHeader *)acpi_map_table_ro(rsdp->rsdt_addr, sizeof(SdtHeader));
        if (rsdt_tmp && memcmp(rsdt_tmp->signature, "RSDT", 4) == 0 &&
            rsdt_tmp->length >= sizeof(SdtHeader) && rsdt_tmp->length <= 0x100000) {
            const SdtHeader *rsdt = (const SdtHeader *)acpi_map_table_ro(rsdp->rsdt_addr, rsdt_tmp->length);
            if (rsdt && checksum_ok(rsdt, rsdt->length)) {
                u32 count = (rsdt->length - (u32)sizeof(SdtHeader)) / 4;
                const u32 *ptrs = (const u32 *)((const u8 *)rsdt + sizeof(SdtHeader));
                for (u32 i = 0; i < count; i++) inspect_table(ptrs[i]);
            }
        }
    }
    acpi_finalize_hw();
}

const AcpiInfo *acpi_info(void) {
    return &g_acpi;
}

void acpi_get_user_info(OliveAcpiInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->valid = g_acpi.valid ? 1U : 0U;
    out->rsdp_revision = g_acpi.rsdp_revision;
    memcpy(out->rsdp_oem_id, g_acpi.rsdp_oem_id, sizeof(out->rsdp_oem_id));
    out->preferred_pm_profile = g_acpi.preferred_pm_profile;

    u32 flags = 0;
    if (g_acpi.used_xsdt)      flags |= OLIVE_ACPI_FLAG_XSDT;
    if (g_acpi.has_fadt)       flags |= OLIVE_ACPI_FLAG_FADT;
    if (g_acpi.has_hpet)       flags |= OLIVE_ACPI_FLAG_HPET;
    if (g_acpi.mcfg_count > 0) flags |= OLIVE_ACPI_FLAG_MCFG;
    if (g_acpi.has_dsdt)       flags |= OLIVE_ACPI_FLAG_DSDT;
    if (g_acpi.has_ecdt)       flags |= OLIVE_ACPI_FLAG_ECDT;
    if (g_acpi.has_s5)         flags |= OLIVE_ACPI_FLAG_S5;
    if (g_acpi.has_reset_reg)  flags |= OLIVE_ACPI_FLAG_RESET;
    if (g_acpi.hw_reduced)     flags |= OLIVE_ACPI_FLAG_HW_RED;
    if (g_acpi.has_legacy_pic) flags |= OLIVE_ACPI_FLAG_LEGACY_PIC;
    out->flags = flags;

    out->table_count = g_acpi.table_count;
    out->cpu_count = g_acpi.cpu_count;
    out->ioapic_count = g_acpi.ioapic_count;
    out->iso_count = g_acpi.iso_count;
    out->mcfg_count = g_acpi.mcfg_count;
    out->sci_int = g_acpi.sci_int;
    out->pm_tmr_32 = g_acpi.pm_tmr_32 ? 1U : 0U;
    out->pm1a_evt_addr = g_acpi.pm1a_evt_addr;
    out->pm1a_cnt_addr = g_acpi.pm1a_cnt_addr;
    out->pm_tmr_addr = g_acpi.pm_tmr_addr;
    out->reset_addr = g_acpi.reset_addr;
    out->has_s5 = g_acpi.has_s5 ? 1U : 0U;
    out->s5_typa = g_acpi.s5_typa;
    out->s5_typb = g_acpi.s5_typb;
    out->has_reset_reg = g_acpi.has_reset_reg ? 1U : 0U;
    out->hw_reduced = g_acpi.hw_reduced ? 1U : 0U;
    out->has_8042 = g_acpi.has_8042 ? 1U : 0U;
    out->ec_present = g_acpi.ec_present ? 1U : 0U;
    out->ec_cmd_port = g_acpi.ec_cmd_port;
    out->ec_data_port = g_acpi.ec_data_port;
    out->ec_mmio_present = g_acpi.ec_mmio_present ? 1U : 0U;
    out->pecm_space = g_acpi.pecm_space;
    out->ec_mmio_len = g_acpi.ec_mmio_len;
    out->ec_mmio_phys = g_acpi.ec_mmio_phys;
    out->pecm_addr = g_acpi.pecm_addr;
    out->ramb_val = g_acpi.ramb_val;
    memcpy(out->ec_mmio_region, g_acpi.ec_mmio_region, sizeof(out->ec_mmio_region));

    for (u32 i = 0; i < g_acpi.table_count && i < OLIVE_ACPI_MAX_TABLES; i++) {
        const AcpiTableEntry *src = &g_acpi.tables[i];
        OliveAcpiTableDesc *dst = &out->tables[i];
        memcpy(dst->signature, src->signature, 5);
        dst->revision = src->revision;
        dst->checksum_ok = src->checksum_ok;
        dst->is_dsdt = src->is_dsdt;
        dst->length = src->length;
        memcpy(dst->oem_id, src->oem_id, 7);
        memcpy(dst->oem_table_id, src->oem_table_id, 9);
        dst->oem_revision = src->oem_revision;
        dst->phys_addr = src->phys_addr;
    }
}

i64 acpi_read_table_bytes(u32 idx, u32 offset, u8 *dst, u32 max_len) {
    if (idx >= g_acpi.table_count) return OLIVE_ERR_NOTFOUND;
    const AcpiTableEntry *e = &g_acpi.tables[idx];
    if (!e->virt || !dst) return OLIVE_ERR_INVAL;
    if (offset >= e->length) return 0;
    u32 avail = e->length - offset;
    u32 take = (avail < max_len) ? avail : max_len;
    if (take > OLIVE_ACPI_MAX_TABLE_READ) take = OLIVE_ACPI_MAX_TABLE_READ;
    memcpy(dst, e->virt + offset, take);
    return (i64)take;
}

void acpi_get_telemetry(OliveAcpiTelemetry *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->pm_timer_hz = 3579545U;

    if (g_acpi.pm_tmr_addr != 0) {
        u32 ticks = 0;
        if (g_acpi.pm_tmr_mmio && g_acpi.pm_tmr_ptr) {
            ticks = *(volatile u32 *)g_acpi.pm_tmr_ptr;
        } else if (!g_acpi.pm_tmr_mmio && g_acpi.pm_tmr_addr <= 0xFFFFULL) {
            ticks = inl((u16)g_acpi.pm_tmr_addr);
        }
        if (!g_acpi.pm_tmr_32) ticks &= 0x00FFFFFFU;
        out->pm_timer_valid = 1U;
        out->pm_timer_32 = g_acpi.pm_tmr_32 ? 1U : 0U;
        out->pm_timer_ticks = ticks;
    }

    if (g_acpi.pm1a_evt_addr != 0) {
        u16 sts = 0, en = 0, cnt = 0;
        u16 en_off = (u16)(g_acpi.pm1_evt_len >= 4 ? (g_acpi.pm1_evt_len / 2) : 2);
        if (g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_ptr) {
            sts = *(volatile u16 *)g_acpi.pm1a_evt_ptr;
            en = *(volatile u16 *)(g_acpi.pm1a_evt_ptr + en_off);
        } else if (!g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_addr + en_off <= 0xFFFFULL) {
            sts = inw((u16)g_acpi.pm1a_evt_addr);
            en = inw((u16)(g_acpi.pm1a_evt_addr + en_off));
        }
        if (g_acpi.pm1a_cnt_mmio && g_acpi.pm1a_mmio) {
            cnt = *(volatile u16 *)g_acpi.pm1a_mmio;
        } else if (!g_acpi.pm1a_cnt_mmio && g_acpi.pm1a_cnt_addr != 0 && g_acpi.pm1a_cnt_addr <= 0xFFFFULL) {
            cnt = inw((u16)g_acpi.pm1a_cnt_addr);
        }
        out->pm1_valid = 1U;
        out->pm1_sts = sts;
        out->pm1_en = en;
        out->pm1_cnt = cnt;
    }

    /* Intel thermal & power MSRs (strictly gated by CPUID leaf 6 feature bits) */
    const CpuFeatures *cf = cpu_features();
    if (cf->max_leaf >= 6 && memcmp(cf->vendor, "GenuineIntel", 12) == 0) {
        u32 a = 0, b = 0, c = 0, d = 0;
        cpuid(6, 0, &a, &b, &c, &d);
        if (a & (1U << 1)) out->turbo_supported = 1U;
        if (a & (1U << 7)) out->hwp_supported = 1U;
        if (a & ((1U << 0) | (1U << 6))) {
            u64 tt = rdmsr(0x1A2U); /* IA32_TEMPERATURE_TARGET */
            i32 tj = (i32)((tt >> 16) & 0xFFU);
            if (tj <= 0 || tj > 150) tj = 100;
            out->tj_max_c = tj;
            if (a & (1U << 0)) {
                u64 ts = rdmsr(0x19CU); /* IA32_THERM_STATUS */
                if (ts & (1ULL << 31)) {
                    i32 delta = (i32)((ts >> 16) & 0x7FU);
                    out->cpu_temp_valid = 1U;
                    out->cpu_temp_c = tj - delta;
                }
            }
            if (a & (1U << 6)) {
                u64 ps = rdmsr(0x1B1U); /* IA32_PACKAGE_THERM_STATUS */
                if (ps & (1ULL << 31)) {
                    i32 delta = (i32)((ps >> 16) & 0x7FU);
                    out->pkg_temp_valid = 1U;
                    out->pkg_temp_c = tj - delta;
                }
            }
        }
        if (c & (1U << 0)) {
            out->mperf = rdmsr(0xE7U); /* IA32_MPERF */
            out->aperf = rdmsr(0xE8U); /* IA32_APERF */
        }
    }

    if (g_acpi.ec_present && g_acpi.ec_cmd_port != 0) {
        u8 st = inb(g_acpi.ec_cmd_port);
        if (st != 0xFF) {
            out->ec_present = 1U;
            out->ec_status = st;
        }
    }
}

i64 acpi_clear_pm1_sts(u16 mask) {
    u16 safe = (u16)(mask & (u16)OLIVE_ACPI_PM1_SAFE_W1C);
    if (safe == 0) return OLIVE_OK;
    if (g_acpi.pm1a_evt_addr == 0) return OLIVE_ERR_NOTFOUND;
    if (g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_ptr) {
        *(volatile u16 *)g_acpi.pm1a_evt_ptr = safe;
    } else if (!g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_addr <= 0xFFFFULL) {
        outw((u16)g_acpi.pm1a_evt_addr, safe);
    } else {
        return OLIVE_ERR_NOTFOUND;
    }
    return OLIVE_OK;
}

static bool ec_wait_ibf_clear(u16 cmd_port) {
    if ((inb(cmd_port) & 0x02U) == 0) return true;
    u64 dl = timer_now_ns() + 20000000ULL; /* 20 ms */
    while (timer_now_ns() < dl) {
        if ((inb(cmd_port) & 0x02U) == 0) return true;
        timer_busy_wait_us(10);
    }
    return false;
}

static bool ec_wait_obf_set(u16 cmd_port) {
    if ((inb(cmd_port) & 0x01U) != 0) return true;
    u64 dl = timer_now_ns() + 20000000ULL; /* 20 ms */
    while (timer_now_ns() < dl) {
        if ((inb(cmd_port) & 0x01U) != 0) return true;
        timer_busy_wait_us(10);
    }
    return false;
}

i64 acpi_ec_read_byte(u8 reg, u8 *out_val) {
    if (!out_val) return OLIVE_ERR_INVAL;
    if (!g_acpi.ec_present || g_acpi.ec_cmd_port == 0 || g_acpi.ec_data_port == 0) {
        return OLIVE_ERR_NOTFOUND;
    }
    u64 flags = spin_lock_irqsave(&g_ec_lock);
    bool ok = false;
    u8 val = 0;
    if (ec_wait_ibf_clear(g_acpi.ec_cmd_port)) {
        for (int d = 0; d < 16 && (inb(g_acpi.ec_cmd_port) & 0x01U); d++) {
            (void)inb(g_acpi.ec_data_port);
        }
        outb(g_acpi.ec_cmd_port, 0x80U); /* RD_EC (read-only) */
        if (ec_wait_ibf_clear(g_acpi.ec_cmd_port)) {
            outb(g_acpi.ec_data_port, reg);
            if (ec_wait_obf_set(g_acpi.ec_cmd_port)) {
                val = inb(g_acpi.ec_data_port);
                ok = true;
            }
        }
    }
    spin_unlock_irqrestore(&g_ec_lock, flags);
    if (!ok) return OLIVE_ERR_AGAIN;
    *out_val = val;
    return OLIVE_OK;
}

i64 acpi_ec_mem_read_byte(u32 offset, u8 *out_val) {
    if (!out_val) return OLIVE_ERR_INVAL;
    if (!g_acpi.ec_mmio_present || !g_acpi.ec_mmio_virt) return OLIVE_ERR_NOTFOUND;
    if (offset >= g_acpi.ec_mmio_len) return OLIVE_ERR_INVAL;
    *out_val = g_acpi.ec_mmio_virt[offset];
    return OLIVE_OK;
}

i64 acpi_enable_sci(void) {
    if (g_acpi.hw_reduced) return OLIVE_OK;
    if (g_acpi.pm1a_cnt_addr == 0) return OLIVE_ERR_NOTFOUND;
    if (g_acpi.pm1a_cnt_mmio) {
        if (!g_acpi.pm1a_mmio) return OLIVE_ERR_NOTFOUND;
        if (*(volatile u16 *)g_acpi.pm1a_mmio & 1U) return OLIVE_OK;
    } else if (inw((u16)g_acpi.pm1a_cnt_addr) & 1U) {
        return OLIVE_OK;
    }
    if (g_acpi.smi_cmd == 0 || g_acpi.acpi_enable == 0) return OLIVE_ERR_NOTFOUND;
    outb((u16)g_acpi.smi_cmd, g_acpi.acpi_enable);
    for (int i = 0; i < 300; i++) {
        u16 val = g_acpi.pm1a_cnt_mmio ? *(volatile u16 *)g_acpi.pm1a_mmio
                                       : inw((u16)g_acpi.pm1a_cnt_addr);
        if (val & 1U) return OLIVE_OK;
        timer_busy_wait_us(1000);
    }
    return OLIVE_ERR_AGAIN;
}

static usize ac_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize ac_u64(char *dst, usize pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

u32 acpi_status_text(char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    OliveAcpiTelemetry tel;
    acpi_get_telemetry(&tel);

    usize p = 0;
    p = ac_str(buf, p, max_len, "  RSDP rev=");
    p = ac_u64(buf, p, max_len, g_acpi.rsdp_revision);
    p = ac_str(buf, p, max_len, g_acpi.used_xsdt ? " (XSDT)" : " (RSDT)");
    p = ac_str(buf, p, max_len, "  OEM=");
    p = ac_str(buf, p, max_len, g_acpi.rsdp_oem_id);
    p = ac_str(buf, p, max_len, "  tables=");
    p = ac_u64(buf, p, max_len, g_acpi.table_count);
    p = ac_str(buf, p, max_len, "  SCI=");
    p = ac_u64(buf, p, max_len, g_acpi.sci_int);
    p = ac_str(buf, p, max_len, "\n  S5=");
    p = ac_str(buf, p, max_len, g_acpi.has_s5 ? "yes" : "no");
    p = ac_str(buf, p, max_len, "  HWRed=");
    p = ac_str(buf, p, max_len, g_acpi.hw_reduced ? "yes" : "no");
    p = ac_str(buf, p, max_len, "  EC=");
    p = ac_str(buf, p, max_len, g_acpi.ec_present ? "present" : "none");
    if (tel.pm_timer_valid) {
        p = ac_str(buf, p, max_len, "  PM_TMR=");
        p = ac_u64(buf, p, max_len, tel.pm_timer_ticks);
    }
    if (tel.pkg_temp_valid || tel.cpu_temp_valid) {
        p = ac_str(buf, p, max_len, "\n  Thermal: ");
        if (tel.cpu_temp_valid) {
            p = ac_str(buf, p, max_len, "core=");
            p = ac_u64(buf, p, max_len, (u64)(tel.cpu_temp_c > 0 ? tel.cpu_temp_c : 0));
            p = ac_str(buf, p, max_len, "C ");
        }
        if (tel.pkg_temp_valid) {
            p = ac_str(buf, p, max_len, "pkg=");
            p = ac_u64(buf, p, max_len, (u64)(tel.pkg_temp_c > 0 ? tel.pkg_temp_c : 0));
            p = ac_str(buf, p, max_len, "C ");
        }
        p = ac_str(buf, p, max_len, "TjMax=");
        p = ac_u64(buf, p, max_len, (u64)(tel.tj_max_c > 0 ? tel.tj_max_c : 0));
        p = ac_str(buf, p, max_len, "C");
    }
    p = ac_str(buf, p, max_len, "\n  Tables: ");
    for (u32 i = 0; i < g_acpi.table_count && p + 8 < max_len; i++) {
        if (i > 0) p = ac_str(buf, p, max_len, " ");
        p = ac_str(buf, p, max_len, g_acpi.tables[i].signature);
    }
    p = ac_str(buf, p, max_len, "\n");
    buf[p] = 0;
    return (u32)p;
}

bool acpi_selftest(void) {
    if (sizeof(SdtHeader) != 36 || sizeof(AcpiGas) != 12) return false;
    u8 test_ok[4] = { 0x10, 0x20, 0x30, 0xA0 };
    u8 test_bad[4] = { 0x10, 0x20, 0x30, 0x01 };
    if (!checksum_ok(test_ok, 4)) return false;
    if (checksum_ok(test_bad, 4)) return false;

    /* Pure-AML parse test for ASUS PECM/RAMB/ECW1 (no hardware I/O) */
    static const u8 k_ec_mmio_aml[] = {
        /* OperationRegion(PECM, SystemIO, 0x0250, 2) */
        0x5B, 0x80, 'P', 'E', 'C', 'M', 0x01, 0x0B, 0x50, 0x02, 0x0A, 0x02,
        /* Field(PECM, ByteAcc) { EIND, 8, EDAT, 8 } */
        0x5B, 0x81, 0x10, 'P', 'E', 'C', 'M', 0x11,
        'E', 'I', 'N', 'D', 0x08, 'E', 'D', 'A', 'T', 0x08,
        /* IndexField(EIND, EDAT, ByteAcc) { Offset(0xE0), RAMB, 32 } */
        0x5B, 0x86, 0x12, 'E', 'I', 'N', 'D', 'E', 'D', 'A', 'T', 0x01,
        0x00, 0x40, 0x70, 'R', 'A', 'M', 'B', 0x20,
        /* OperationRegion(ECW1, SystemMemory, Add(RAMB, 0x00, Zero), 0x0100) */
        0x5B, 0x80, 'E', 'C', 'W', '1', 0x00, 0x72, 'R', 'A', 'M', 'B', 0x00, 0x00,
        0x0B, 0x00, 0x01,
        /* Field(ECW1, ByteAcc) { Offset(0x01), EPWS, 8, Offset(0x12), B0VL, 16, B0RC, 16, B0FC, 16, B0ST, 16, B0CC, 16 } */
        0x5B, 0x81, 0x29, 'E', 'C', 'W', '1', 0x11,
        0x00, 0x08, 'E', 'P', 'W', 'S', 0x08,
        0x00, 0x40, 0x08,
        'B', '0', 'V', 'L', 0x10, 'B', '0', 'R', 'C', 0x10,
        'B', '0', 'F', 'C', 0x10, 'B', '0', 'S', 'T', 0x10,
        'B', '0', 'C', 'C', 0x10
    };
    AcpiEcMmioDesc d;
    acpi_parse_ec_mmio_aml(k_ec_mmio_aml, (u32)sizeof(k_ec_mmio_aml), &d, true, 0xFE000000U);
    if (!d.found_ramb || d.ramb_off != 0xE0U) return false;
    if (!d.found_pecm_field || d.eind_off != 0U || d.edat_off != 1U) return false;
    if (!d.found_pecm_opreg || d.pecm_space != 1U || d.pecm_addr != 0x0250ULL) return false;
    if (!d.found_bat_opreg || memcmp(d.bat_reg, "ECW1", 4) != 0) return false;
    if (!d.bat_phys_ok || d.bat_phys != 0xFE000000ULL || d.bat_len != 0x0100U) return false;

    OliveAcpiTelemetry tel;
    acpi_get_telemetry(&tel);
    return tel.pm_timer_hz == 3579545U;
}
