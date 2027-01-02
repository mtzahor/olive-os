#include "acpi.h"
#include <olive/syscall.h>
#include "arch/x86_64/cpu.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "pci/pci.h"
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

static void parse_dsdt_sleep_states(u64 dsdt_phys) {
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
        bool is_s5 = (memcmp(aml + i, "_S5_", 4) == 0);
        bool is_s3 = (memcmp(aml + i, "_S3_", 4) == 0);
        if (!is_s5 && !is_s3) continue;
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
        if (is_s5 && !g_acpi.has_s5) {
            g_acpi.s5_typa = typa & 0x07U;
            g_acpi.s5_typb = typb & 0x07U;
            g_acpi.has_s5 = true;
        } else if (is_s3 && !g_acpi.has_s3) {
            g_acpi.s3_typa = typa & 0x07U;
            g_acpi.s3_typb = typb & 0x07U;
            g_acpi.has_s3 = true;
        }
        if (g_acpi.has_s3 && g_acpi.has_s5) return;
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
    g_acpi.low_power_s0_idle = (f->flags & (1U << 21)) != 0;
    g_acpi.pm_tmr_32 = (f->flags & (1U << 8)) != 0;
    g_acpi.gpe0_len = f->gpe0_len;
    if (hdr->length >= 232 && f->x_gpe0_blk.address != 0) {
        g_acpi.gpe0_addr = f->x_gpe0_blk.address;
    } else if (f->gpe0_blk != 0) {
        g_acpi.gpe0_addr = f->gpe0_blk;
    }
    u64 facs_p = (hdr->length >= 140 && f->x_firmware_ctrl != 0)
                     ? f->x_firmware_ctrl
                     : (u64)f->firmware_ctrl;
    if (facs_p != 0) {
        const u8 *facs = acpi_map_table_ro(facs_p, 64);
        if (facs && memcmp(facs, "FACS", 4) == 0) {
            g_acpi.has_facs = true;
            g_acpi.facs_phys = facs_p;
        }
    }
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
    parse_dsdt_sleep_states(dsdt_phys);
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

/* ==================== EC Range Validation & Mapping (discovery lives in userspace) ==================== */

static bool ranges_overlap(u64 a, u64 alen, u64 b, u64 blen) {
    if (alen == 0 || blen == 0) return false;
    u64 a_end = (alen > (~0ULL) - a) ? (~0ULL) : (a + alen);
    u64 b_end = (blen > (~0ULL) - b) ? (~0ULL) : (b + blen);
    return a < b_end && b < a_end;
}

bool acpi_validate_ec_mmio_range(u64 phys, usize len) {
    if (len == 0 || len > OLIVE_ACPI_MAX_EC_MMIO_LEN) return false;
    if (phys < 0x100000ULL || phys >= 0x1000000000000ULL) return false;
    if (phys > (~0ULL) - (u64)len) return false;
    if (pmm_overlaps_usable_ram(phys, len)) return false;

    if (g_acpi.lapic_phys != 0 && ranges_overlap(phys, (u64)len, g_acpi.lapic_phys, PAGE_SIZE)) {
        return false;
    }
    if (g_acpi.has_hpet && g_acpi.hpet_phys != 0 &&
        ranges_overlap(phys, (u64)len, g_acpi.hpet_phys, PAGE_SIZE)) {
        return false;
    }
    for (u32 i = 0; i < g_acpi.ioapic_count; i++) {
        if (g_acpi.ioapics[i].phys_addr != 0 &&
            ranges_overlap(phys, (u64)len, g_acpi.ioapics[i].phys_addr, PAGE_SIZE)) {
            return false;
        }
    }
    /* Reject every PCIe MCFG/ECAM configuration window */
    for (u32 i = 0; i < g_acpi.mcfg_count; i++) {
        u64 mcfg_base = g_acpi.mcfg[i].base_addr;
        if (mcfg_base == 0) continue;
        u64 n_buses = (g_acpi.mcfg[i].end_bus >= g_acpi.mcfg[i].start_bus)
                          ? ((u64)g_acpi.mcfg[i].end_bus - (u64)g_acpi.mcfg[i].start_bus + 1ULL)
                          : 256ULL;
        u64 mcfg_len = n_buses << 20;
        if (ranges_overlap(phys, (u64)len, mcfg_base, mcfg_len)) {
            return false;
        }
    }
    /* Reject PCI device MMIO BARs and GOP framebuffer */
    if (pci_overlaps_mmio_bar(phys, len)) {
        return false;
    }
    /* Reject ACPI MMIO registers */
    if (g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_addr != 0 &&
        ranges_overlap(phys, (u64)len, g_acpi.pm1a_evt_addr, g_acpi.pm1_evt_len ? g_acpi.pm1_evt_len : 4ULL)) {
        return false;
    }
    if (g_acpi.pm1a_cnt_mmio && g_acpi.pm1a_cnt_addr != 0 &&
        ranges_overlap(phys, (u64)len, g_acpi.pm1a_cnt_addr, 4ULL)) {
        return false;
    }
    if (g_acpi.pm1b_cnt_mmio && g_acpi.pm1b_cnt_addr != 0 &&
        ranges_overlap(phys, (u64)len, g_acpi.pm1b_cnt_addr, 4ULL)) {
        return false;
    }
    if (g_acpi.pm_tmr_mmio && g_acpi.pm_tmr_addr != 0 &&
        ranges_overlap(phys, (u64)len, g_acpi.pm_tmr_addr, 4ULL)) {
        return false;
    }
    if (g_acpi.has_reset_reg && g_acpi.reset_addr_space == 0U && g_acpi.reset_addr != 0 &&
        ranges_overlap(phys, (u64)len, g_acpi.reset_addr, 4ULL)) {
        return false;
    }
    if (g_acpi.has_sleep_ctrl && g_acpi.sleep_ctrl_space == 0U && g_acpi.sleep_ctrl_addr != 0 &&
        ranges_overlap(phys, (u64)len, g_acpi.sleep_ctrl_addr, 4ULL)) {
        return false;
    }
    return true;
}

bool acpi_validate_ec_io_range(u64 base, u32 max_off) {
    if (base < 0x100ULL || max_off > 0xFFU) return false;
    if (base + (u64)max_off > 0xFFFFULL) return false;
    u64 len = (u64)max_off + 1ULL;
    /* Reject PCI config/reset (0xCF8..0xCFF) and COM1 (0x3F8..0x3FF) */
    if (ranges_overlap(base, len, 0xCF8ULL, 8ULL)) return false;
    if (ranges_overlap(base, len, 0x3F8ULL, 8ULL)) return false;
    if (g_acpi.pm1a_evt_addr != 0 && !g_acpi.pm1a_evt_mmio &&
        ranges_overlap(base, len, g_acpi.pm1a_evt_addr, g_acpi.pm1_evt_len ? g_acpi.pm1_evt_len : 4ULL)) {
        return false;
    }
    if (g_acpi.pm1a_cnt_addr != 0 && !g_acpi.pm1a_cnt_mmio &&
        ranges_overlap(base, len, g_acpi.pm1a_cnt_addr, 2ULL)) {
        return false;
    }
    if (g_acpi.pm_tmr_addr != 0 && !g_acpi.pm_tmr_mmio &&
        ranges_overlap(base, len, g_acpi.pm_tmr_addr, 4ULL)) {
        return false;
    }
    if (g_acpi.smi_cmd != 0 && ranges_overlap(base, len, (u64)g_acpi.smi_cmd, 1ULL)) {
        return false;
    }
    if (g_acpi.has_reset_reg && g_acpi.reset_addr_space == 1U && g_acpi.reset_addr != 0 &&
        ranges_overlap(base, len, g_acpi.reset_addr, 1ULL)) {
        return false;
    }
    if (pci_overlaps_io_bar(base, len)) {
        return false;
    }
    return true;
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
    if (g_acpi.has_s3)         flags |= OLIVE_ACPI_FLAG_S3;
    if (g_acpi.low_power_s0_idle) flags |= OLIVE_ACPI_FLAG_S0IX;
    if (g_acpi.has_facs)       flags |= OLIVE_ACPI_FLAG_FACS;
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
    out->ec_index_present = g_acpi.ec_index_registered ? 1U : 0U;
    out->ec_mmio_len = g_acpi.ec_mmio_len;
    out->ec_mmio_phys = g_acpi.ec_mmio_phys;
    out->ec_index_space = g_acpi.ec_index_space;
    out->ec_index_eind_off = g_acpi.ec_index_eind_off;
    out->ec_index_edat_off = g_acpi.ec_index_edat_off;
    out->ec_config_locked = g_acpi.ec_config_locked ? 1U : 0U;
    out->ec_index_base = g_acpi.ec_index_base;
    out->has_s3 = g_acpi.has_s3 ? 1U : 0U;
    out->s3_typa = g_acpi.s3_typa;
    out->s3_typb = g_acpi.s3_typb;
    out->low_power_s0_idle = g_acpi.low_power_s0_idle ? 1U : 0U;
    out->has_facs = g_acpi.has_facs ? 1U : 0U;
    out->gpe0_len = g_acpi.gpe0_len;
    out->facs_phys = g_acpi.facs_phys;
    out->gpe0_addr = g_acpi.gpe0_addr;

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

bool acpi_read_pm1_sts(u16 *out_sts) {
    if (!out_sts || g_acpi.pm1a_evt_addr == 0) return false;
    if (g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_ptr) {
        *out_sts = *(volatile u16 *)g_acpi.pm1a_evt_ptr;
        return true;
    }
    if (!g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_addr <= 0xFFFFULL) {
        *out_sts = inw((u16)g_acpi.pm1a_evt_addr);
        return true;
    }
    return false;
}

void acpi_set_pm1_en(u16 mask) {
    if (g_acpi.pm1a_evt_addr == 0) return;
    u16 en_off = (u16)(g_acpi.pm1_evt_len >= 4 ? (g_acpi.pm1_evt_len / 2) : 2);
    if (g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_ptr) {
        *(volatile u16 *)(g_acpi.pm1a_evt_ptr + en_off) = mask;
    } else if (!g_acpi.pm1a_evt_mmio && g_acpi.pm1a_evt_addr + en_off <= 0xFFFFULL) {
        outw((u16)(g_acpi.pm1a_evt_addr + en_off), mask);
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

i64 acpi_ec_index_reg(const OliveAcpiEcIndexRegReq *req) {
    if (!req || req->eind_off == req->edat_off) return OLIVE_ERR_INVAL;
    u32 max_off = (req->eind_off > req->edat_off) ? (u32)req->eind_off : (u32)req->edat_off;
    u64 flags = spin_lock_irqsave(&g_ec_lock);
    if (g_acpi.ec_config_locked || g_acpi.ec_index_registered) {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_BUSY;
    }
    if (req->space == 1U) { /* SystemIO */
        if (!acpi_validate_ec_io_range(req->base_addr, max_off)) {
            spin_unlock_irqrestore(&g_ec_lock, flags);
            return OLIVE_ERR_INVAL;
        }
        g_acpi.ec_index_space = 1U;
        g_acpi.ec_index_base = req->base_addr;
        g_acpi.ec_index_eind_off = req->eind_off;
        g_acpi.ec_index_edat_off = req->edat_off;
        g_acpi.ec_index_registered = true;
    } else if (req->space == 0U) { /* SystemMemory */
        u32 plen = max_off + 1U;
        if (!acpi_validate_ec_mmio_range(req->base_addr, plen)) {
            spin_unlock_irqrestore(&g_ec_lock, flags);
            return OLIVE_ERR_INVAL;
        }
        volatile u8 *va = (volatile u8 *)vmm_map_mmio(req->base_addr, plen);
        if (!va) {
            spin_unlock_irqrestore(&g_ec_lock, flags);
            return OLIVE_ERR_NOMEM;
        }
        g_acpi.pecm_mmio_phys = req->base_addr;
        g_acpi.pecm_mmio_len = plen;
        g_acpi.pecm_mmio_virt = va;
        g_acpi.ec_index_space = 0U;
        g_acpi.ec_index_base = req->base_addr;
        g_acpi.ec_index_eind_off = req->eind_off;
        g_acpi.ec_index_edat_off = req->edat_off;
        g_acpi.ec_index_registered = true;
    } else {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_INVAL;
    }
    spin_unlock_irqrestore(&g_ec_lock, flags);
    kprintf("[ACPI] EC index registered space=%u base=0x%lx eind=%u edat=%u\n",
            (u32)req->space, req->base_addr, (u32)req->eind_off, (u32)req->edat_off);
    return OLIVE_OK;
}

i64 acpi_ec_lock(void) {
    u64 flags = spin_lock_irqsave(&g_ec_lock);
    g_acpi.ec_config_locked = true;
    spin_unlock_irqrestore(&g_ec_lock, flags);
    return OLIVE_OK;
}

i64 acpi_ec_index_read(const OliveAcpiEcIndexReq *req, u32 *out_val) {
    if (!req || !out_val) return OLIVE_ERR_INVAL;
    if (req->count == 0 || req->count > 4U) return OLIVE_ERR_INVAL;
    if ((u32)req->reg_off + req->count > 256U) return OLIVE_ERR_INVAL;

    u32 val = 0;
    u64 flags = spin_lock_irqsave(&g_ec_lock);
    if (!g_acpi.ec_index_registered) {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_NOTFOUND;
    }
    if (req->space != g_acpi.ec_index_space ||
        req->base_addr != g_acpi.ec_index_base ||
        req->eind_off != g_acpi.ec_index_eind_off ||
        req->edat_off != g_acpi.ec_index_edat_off) {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_ACCESS;
    }
    if (g_acpi.ec_index_space == 1U) { /* SystemIO */
        u16 base = (u16)g_acpi.ec_index_base;
        for (u32 k = 0; k < req->count; k++) {
            outb((u16)(base + g_acpi.ec_index_eind_off), (u8)(req->reg_off + k));
            u8 b = inb((u16)(base + g_acpi.ec_index_edat_off));
            val |= (u32)b << (k * 8U);
        }
    } else if (g_acpi.ec_index_space == 0U && g_acpi.pecm_mmio_virt != NULL) { /* SystemMemory */
        for (u32 k = 0; k < req->count; k++) {
            g_acpi.pecm_mmio_virt[g_acpi.ec_index_eind_off] = (u8)(req->reg_off + k);
            u8 b = g_acpi.pecm_mmio_virt[g_acpi.ec_index_edat_off];
            val |= (u32)b << (k * 8U);
        }
    } else {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_NOTFOUND;
    }
    spin_unlock_irqrestore(&g_ec_lock, flags);
    *out_val = val;
    return OLIVE_OK;
}

i64 acpi_ec_mem_map(u64 phys, u32 length) {
    u64 flags = spin_lock_irqsave(&g_ec_lock);
    if (g_acpi.ec_config_locked || g_acpi.ec_mmio_present) {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_BUSY;
    }
    if (!acpi_validate_ec_mmio_range(phys, length)) {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_INVAL;
    }
    volatile u8 *va = (volatile u8 *)vmm_map_mmio(phys, length);
    if (!va) {
        spin_unlock_irqrestore(&g_ec_lock, flags);
        return OLIVE_ERR_NOMEM;
    }
    g_acpi.ec_mmio_virt = va;
    g_acpi.ec_mmio_phys = phys;
    g_acpi.ec_mmio_len = (u16)length;
    g_acpi.ec_mmio_present = true;
    spin_unlock_irqrestore(&g_ec_lock, flags);
    kprintf("[ACPI] EC MMIO mapped phys=0x%lx len=0x%x\n", phys, length);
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
    p = ac_str(buf, p, max_len, "\n  S3=");
    p = ac_str(buf, p, max_len, g_acpi.has_s3 ? "yes" : "no");
    p = ac_str(buf, p, max_len, "  S0ix=");
    p = ac_str(buf, p, max_len, g_acpi.low_power_s0_idle ? "yes" : "no");
    p = ac_str(buf, p, max_len, "  S5=");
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

    /* Kernel validates EC MMIO and I/O ranges strictly (AML discovery lives in userspace) */
    if (acpi_validate_ec_mmio_range(0x200000ULL, 4096U)) return false;          /* usable RAM */
    if (acpi_validate_ec_mmio_range(0x1000ULL, 256U)) return false;             /* low < 1 MiB */
    if (acpi_validate_ec_mmio_range(0x1000000000000ULL, 256U)) return false;    /* >= 48-bit */
    if (acpi_validate_ec_mmio_range(0xFE000000ULL, 0U)) return false;           /* zero len */
    if (acpi_validate_ec_mmio_range(0xFE000000ULL, 8192U)) return false;        /* > 4096 */
    if (acpi_validate_ec_mmio_range(~0ULL - 16ULL, 64U)) return false;          /* wraparound */
    if (!acpi_validate_ec_mmio_range(0xFE000000ULL, 0x0100U)) return false;     /* valid MMIO */

    if (acpi_validate_ec_io_range(0x0060ULL, 1U)) return false;                 /* < 0x100 */
    if (acpi_validate_ec_io_range(0x0CF8ULL, 1U)) return false;                 /* PCI CFG/reset */
    if (acpi_validate_ec_io_range(0x03F8ULL, 1U)) return false;                 /* COM1 */
    if (acpi_validate_ec_io_range(0xFFFFULL, 1U)) return false;                 /* overflow */
    if (!acpi_validate_ec_io_range(0x0250ULL, 1U)) return false;                /* valid I/O */

    /* Synthetic PCIe MCFG/ECAM window must be rejected */
    g_acpi.mcfg_count = 1U;
    g_acpi.mcfg[0].base_addr = 0xB0000000ULL;
    g_acpi.mcfg[0].start_bus = 0U;
    g_acpi.mcfg[0].end_bus = 255U;
    bool mcfg_ok = !acpi_validate_ec_mmio_range(0xB0000000ULL, 0x0100U) &&
                   !acpi_validate_ec_mmio_range(0xB0010000ULL, 0x0100U);
    g_acpi.mcfg_count = 0U;
    memset(&g_acpi.mcfg[0], 0, sizeof(g_acpi.mcfg[0]));
    if (!mcfg_ok) return false;

    /* EC index registration state machine (no hardware I/O performed) */
    OliveAcpiEcIndexReq rd_req = { .space = 1U, .eind_off = 0U, .edat_off = 1U, .reg_off = 0xE0U, .count = 4U, .base_addr = 0x0250ULL };
    u32 dummy_val = 0;
    bool sm_ok = true;
    if (acpi_ec_index_read(&rd_req, &dummy_val) != OLIVE_ERR_NOTFOUND) sm_ok = false;

    OliveAcpiEcIndexRegReq reg_req = { .space = 1U, .eind_off = 0U, .edat_off = 1U, .pad0 = 0U, .pad1 = 0U, .base_addr = 0x0250ULL };
    if (acpi_ec_index_reg(&reg_req) != OLIVE_OK) sm_ok = false;
    if (acpi_ec_index_reg(&reg_req) != OLIVE_ERR_BUSY) sm_ok = false;
    OliveAcpiEcIndexRegReq reg_other = reg_req;
    reg_other.base_addr = 0x0260ULL;
    if (acpi_ec_index_reg(&reg_other) != OLIVE_ERR_BUSY) sm_ok = false;

    OliveAcpiEcIndexReq rd_other = rd_req;
    rd_other.base_addr = 0x0260ULL;
    if (acpi_ec_index_read(&rd_other, &dummy_val) != OLIVE_ERR_ACCESS) sm_ok = false;
    OliveAcpiEcIndexReq rd_swap = rd_req;
    rd_swap.eind_off = 1U;
    rd_swap.edat_off = 0U;
    if (acpi_ec_index_read(&rd_swap, &dummy_val) != OLIVE_ERR_ACCESS) sm_ok = false;
    OliveAcpiEcIndexReq rd_mmio = rd_req;
    rd_mmio.space = 0U;
    rd_mmio.base_addr = 0xFE000000ULL;
    if (acpi_ec_index_read(&rd_mmio, &dummy_val) != OLIVE_ERR_ACCESS) sm_ok = false;

    if (acpi_ec_lock() != OLIVE_OK) sm_ok = false;
    if (acpi_ec_mem_map(0xFE000000ULL, 0x0100U) != OLIVE_ERR_BUSY) sm_ok = false;
    memset(&g_acpi, 0, sizeof(g_acpi));
    if (!sm_ok) return false;

    OliveAcpiTelemetry tel;
    acpi_get_telemetry(&tel);
    return tel.pm_timer_hz == 3579545U;
}

bool acpi_post_pci_selftest(void) {
    u32 count = pci_device_count();
    for (u32 i = 0; i < count; i++) {
        const PciDevice *d = pci_device(i);
        if (!d) continue;
        for (int b = 0; b < 6; b++) {
            if (d->bar[b] == 0) continue;
            if (d->bar_is_io[b]) {
                if (acpi_validate_ec_io_range(d->bar[b], 1U)) return false;
            } else {
                if (acpi_validate_ec_mmio_range(d->bar[b], 256U)) return false;
                if (d->bar_size[b] >= 8192U &&
                    acpi_validate_ec_mmio_range(d->bar[b] + 4096ULL, 256U)) {
                    return false;
                }
            }
        }
    }
    for (u32 i = 0; i < g_acpi.mcfg_count; i++) {
        u64 mcfg_base = g_acpi.mcfg[i].base_addr;
        if (mcfg_base == 0) continue;
        if (acpi_validate_ec_mmio_range(mcfg_base, 256U)) return false;
        if (acpi_validate_ec_mmio_range(mcfg_base + 0x10000ULL, 256U)) return false;
    }
    return true;
}
