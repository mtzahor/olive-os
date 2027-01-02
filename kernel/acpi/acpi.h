#pragma once

#include <olive/types.h>
#include <olive/acpi.h>

#define MAX_CPUS    64
#define MAX_IOAPICS 8
#define MAX_ISOS    24
#define MAX_MCFG    8

typedef struct {
    u32 apic_id;
    u32 acpi_id;
    bool enabled;
    bool is_x2apic;
} AcpiCpu;

typedef struct {
    u32 id;
    u64 phys_addr;
    u32 gsi_base;
} AcpiIoApic;

typedef struct {
    u8  bus;
    u8  source_irq;
    u32 gsi;
    u16 flags;
} AcpiIso;

typedef struct {
    u64 base_addr;
    u16 segment;
    u8  start_bus;
    u8  end_bus;
} AcpiMcfgEntry;

typedef struct {
    char signature[5];
    char oem_id[7];
    char oem_table_id[9];
    u8   revision;
    u8   checksum_ok;
    u8   is_dsdt;
    u32  oem_revision;
    u32  length;
    u64  phys_addr;
    const u8 *virt;
} AcpiTableEntry;

typedef struct {
    bool valid;
    bool has_legacy_pic;
    bool used_xsdt;
    u8   rsdp_revision;
    char rsdp_oem_id[7];
    u8   preferred_pm_profile;
    u16  sci_int;
    u64  lapic_phys;

    AcpiTableEntry tables[OLIVE_ACPI_MAX_TABLES];
    u32            table_count;

    AcpiCpu    cpus[MAX_CPUS];
    u32        cpu_count;

    AcpiIoApic ioapics[MAX_IOAPICS];
    u32        ioapic_count;

    AcpiIso    isos[MAX_ISOS];
    u32        iso_count;

    bool has_hpet;
    u64  hpet_phys;
    u32  hpet_event_timer_block_id;
    u16  hpet_min_tick;

    AcpiMcfgEntry mcfg[MAX_MCFG];
    u32           mcfg_count;

    bool has_fadt;
    bool has_dsdt;
    bool has_ecdt;
    bool has_8042;
    bool hw_reduced;
    u32  smi_cmd;
    u8   acpi_enable;
    u8   pm1_evt_len;

    bool has_reset_reg;
    u8   reset_addr_space; /* 0 = MMIO, 1 = System I/O */
    u64  reset_addr;
    u8   reset_value;
    volatile u8 *reset_mmio;

    u64  pm1a_evt_addr;
    bool pm1a_evt_mmio;
    volatile u8 *pm1a_evt_ptr;

    u32  pm1a_cnt_blk;
    u64  pm1a_cnt_addr;
    bool pm1a_cnt_mmio;
    volatile u8 *pm1a_mmio;

    u64  pm1b_cnt_addr;
    bool pm1b_cnt_mmio;
    volatile u8 *pm1b_mmio;

    u64  pm_tmr_addr;
    bool pm_tmr_mmio;
    bool pm_tmr_32;
    volatile u8 *pm_tmr_ptr;

    bool has_sleep_ctrl;
    u8   sleep_ctrl_space;
    u64  sleep_ctrl_addr;
    volatile u8 *sleep_ctrl_mmio;

    bool has_s5;
    u8   s5_typa;
    u8   s5_typb;
    bool has_s3;
    u8   s3_typa;
    u8   s3_typb;
    bool low_power_s0_idle;
    bool has_facs;
    u64  facs_phys;
    u64  gpe0_addr;
    u8   gpe0_len;

    bool ec_present;
    u16  ec_cmd_port;
    u16  ec_data_port;
    bool dsdt_has_ec;
    u16  dsdt_ec_cmd_port;
    u16  dsdt_ec_data_port;

    bool ec_mmio_present;
    u16  ec_mmio_len;
    u64  ec_mmio_phys;
    volatile u8 *ec_mmio_virt;

    bool ec_config_locked;
    bool ec_index_registered;
    u8   ec_index_space;
    u8   ec_index_eind_off;
    u8   ec_index_edat_off;
    u64  ec_index_base;

    u64  pecm_mmio_phys;
    u32  pecm_mmio_len;
    volatile u8 *pecm_mmio_virt;
} AcpiInfo;

void acpi_init(u64 rsdp_phys);
const AcpiInfo *acpi_info(void);
void acpi_get_user_info(OliveAcpiInfo *out);
i64  acpi_read_table_bytes(u32 idx, u32 offset, u8 *dst, u32 max_len);
void acpi_get_telemetry(OliveAcpiTelemetry *out);
bool acpi_read_pm1_sts(u16 *out_sts);
void acpi_set_pm1_en(u16 mask);
i64  acpi_clear_pm1_sts(u16 mask);
i64  acpi_ec_read_byte(u8 reg, u8 *out_val);
i64  acpi_ec_mem_read_byte(u32 offset, u8 *out_val);
bool acpi_validate_ec_mmio_range(u64 phys, usize len);
bool acpi_validate_ec_io_range(u64 base, u32 max_off);
i64  acpi_ec_index_reg(const OliveAcpiEcIndexRegReq *req);
i64  acpi_ec_index_read(const OliveAcpiEcIndexReq *req, u32 *out_val);
i64  acpi_ec_mem_map(u64 phys, u32 length);
i64  acpi_ec_lock(void);
i64  acpi_enable_sci(void);
u32  acpi_status_text(char *buf, usize max_len);
bool acpi_selftest(void);
bool acpi_post_pci_selftest(void);
