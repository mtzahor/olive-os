#pragma once

#include <olive/types.h>

#define OLIVE_ACPI_MAX_TABLES      96U
#define OLIVE_ACPI_MAX_TABLE_READ  (2U * 1024U * 1024U)
#define OLIVE_ACPI_MAX_EC_MMIO_LEN 4096U

/* SYS_ACPI_CTL operations */
#define OLIVE_ACPI_OP_READ_TABLE    1U /* arg1 = table_index, arg2 = OliveAcpiReadReq * */
#define OLIVE_ACPI_OP_TELEMETRY     2U /* arg1 = OliveAcpiTelemetry *, arg2 = 0 */
#define OLIVE_ACPI_OP_CLEAR_PM1_STS 3U /* arg1 = mask (safe W1C bits), arg2 = 0 */
#define OLIVE_ACPI_OP_EC_READ       4U /* arg1 = ec_reg (0..255), arg2 = u8 *val_out */
#define OLIVE_ACPI_OP_POWER_ACTION  5U /* arg1 = OLIVE_ACPI_ACT_*, arg2 = 0 */
#define OLIVE_ACPI_OP_EC_MEM_READ   6U /* arg1 = byte_off (0..ec_mmio_len-1), arg2 = u8 *val_out */
#define OLIVE_ACPI_OP_EC_INDEX_READ 7U /* arg1 = OliveAcpiEcIndexReq *, arg2 = u32 *val_out */
#define OLIVE_ACPI_OP_EC_MEM_MAP    8U /* arg1 = OliveAcpiEcMapReq *, arg2 = 0 (init-only, RIGHT_EC_CONFIG, once at boot) */
#define OLIVE_ACPI_OP_EC_INDEX_REG  9U /* arg1 = const OliveAcpiEcIndexRegReq *, arg2 = 0 (init-only, RIGHT_EC_CONFIG, once at boot) */
#define OLIVE_ACPI_OP_EC_LOCK      10U /* arg1 = 0, arg2 = 0 (init-only, RIGHT_EC_CONFIG, seals EC boot registration) */

/* Power actions for OLIVE_ACPI_OP_POWER_ACTION */
#define OLIVE_ACPI_ACT_POWEROFF   1U
#define OLIVE_ACPI_ACT_REBOOT     2U
#define OLIVE_ACPI_ACT_ENABLE_SCI 3U

/* PM1 status register bits */
#define OLIVE_ACPI_PM1_TMR_STS    (1U << 0)
#define OLIVE_ACPI_PM1_GBL_STS    (1U << 5)
#define OLIVE_ACPI_PM1_PWRBTN_STS (1U << 8)
#define OLIVE_ACPI_PM1_SLPBTN_STS (1U << 9)
#define OLIVE_ACPI_PM1_RTC_STS    (1U << 10)
#define OLIVE_ACPI_PM1_SAFE_W1C   0x0721U

/* OliveAcpiInfo flags */
#define OLIVE_ACPI_FLAG_XSDT      (1U << 0)
#define OLIVE_ACPI_FLAG_FADT      (1U << 1)
#define OLIVE_ACPI_FLAG_HPET      (1U << 2)
#define OLIVE_ACPI_FLAG_MCFG      (1U << 3)
#define OLIVE_ACPI_FLAG_DSDT      (1U << 4)
#define OLIVE_ACPI_FLAG_ECDT      (1U << 5)
#define OLIVE_ACPI_FLAG_S5        (1U << 6)
#define OLIVE_ACPI_FLAG_RESET     (1U << 7)
#define OLIVE_ACPI_FLAG_HW_RED    (1U << 8)
#define OLIVE_ACPI_FLAG_LEGACY_PIC (1U << 9)

typedef struct {
    char signature[5];
    u8   revision;
    u8   checksum_ok;
    u8   is_dsdt;
    u32  length;
    char oem_id[7];
    u8   pad0;
    char oem_table_id[9];
    u8   pad1[3];
    u32  oem_revision;
    u64  phys_addr;
} OliveAcpiTableDesc;

typedef struct {
    u32  valid;
    u32  rsdp_revision;
    char rsdp_oem_id[7];
    u8   preferred_pm_profile;
    u32  flags;
    u32  table_count;
    u32  cpu_count;
    u32  ioapic_count;
    u32  iso_count;
    u32  mcfg_count;
    u16  sci_int;
    u16  pm_tmr_32;
    u64  pm1a_evt_addr;
    u64  pm1a_cnt_addr;
    u64  pm_tmr_addr;
    u64  reset_addr;
    u8   has_s5;
    u8   s5_typa;
    u8   s5_typb;
    u8   has_reset_reg;
    u8   hw_reduced;
    u8   has_8042;
    u8   ec_present;
    u8   pad2;
    u16  ec_cmd_port;
    u16  ec_data_port;
    u8   ec_mmio_present;
    u8   ec_index_present;
    u16  ec_mmio_len;       /* mapped length in bytes (0..4096) */
    u64  ec_mmio_phys;      /* kernel-validated/mapped EC MMIO physical base */
    u8   ec_index_space;    /* 0 = SystemMemory, 1 = SystemIO */
    u8   ec_index_eind_off;
    u8   ec_index_edat_off;
    u8   ec_config_locked;  /* 1 once init sealed EC boot registration */
    u32  pad_ec2;
    u64  ec_index_base;
    OliveAcpiTableDesc tables[OLIVE_ACPI_MAX_TABLES];
} OliveAcpiInfo;

typedef struct {
    u8  space;     /* 0 = SystemMemory, 1 = SystemIO */
    u8  eind_off;  /* index register byte offset (0..255) */
    u8  edat_off;  /* data register byte offset (0..255) */
    u8  reg_off;   /* starting index byte to read */
    u32 count;     /* bytes to read (1..4) */
    u64 base_addr; /* physical MMIO or SystemIO base address */
} OliveAcpiEcIndexReq;

typedef struct {
    u8  space;     /* 0 = SystemMemory, 1 = SystemIO */
    u8  eind_off;  /* index register byte offset (0..255) */
    u8  edat_off;  /* data register byte offset (0..255) */
    u8  pad0;
    u32 pad1;
    u64 base_addr; /* physical MMIO or SystemIO base address */
} OliveAcpiEcIndexRegReq;

typedef struct {
    u64 phys_addr;
    u32 length;
    u32 pad;
} OliveAcpiEcMapReq;

typedef struct {
    u32 offset;
    u32 max_len;
    u64 buf_ptr;
} OliveAcpiReadReq;

typedef struct {
    u32 pm_timer_valid;
    u32 pm_timer_32;
    u32 pm_timer_ticks;
    u32 pm_timer_hz;
    u32 pm1_valid;
    u16 pm1_sts;
    u16 pm1_en;
    u16 pm1_cnt;
    u16 pad0;
    u32 cpu_temp_valid;
    i32 cpu_temp_c;
    u32 pkg_temp_valid;
    i32 pkg_temp_c;
    i32 tj_max_c;
    u32 hwp_supported;
    u32 turbo_supported;
    u32 ec_present;
    u8  ec_status;
    u8  pad1[3];
    u64 aperf;
    u64 mperf;
} OliveAcpiTelemetry;
