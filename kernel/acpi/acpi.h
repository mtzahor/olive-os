#pragma once

#include <olive/types.h>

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
    bool valid;
    bool has_legacy_pic;
    u64  lapic_phys;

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
    bool has_8042;
    bool hw_reduced;
    u32  smi_cmd;
    u8   acpi_enable;

    bool has_reset_reg;
    u8   reset_addr_space; /* 0 = MMIO, 1 = System I/O */
    u64  reset_addr;
    u8   reset_value;
    volatile u8 *reset_mmio;

    u32  pm1a_cnt_blk;
    u64  pm1a_cnt_addr;
    bool pm1a_cnt_mmio;
    volatile u8 *pm1a_mmio;

    u64  pm1b_cnt_addr;
    bool pm1b_cnt_mmio;
    volatile u8 *pm1b_mmio;

    bool has_sleep_ctrl;
    u8   sleep_ctrl_space;
    u64  sleep_ctrl_addr;
    volatile u8 *sleep_ctrl_mmio;

    bool has_s5;
    u8   s5_typa;
    u8   s5_typb;
} AcpiInfo;

void acpi_init(u64 rsdp_phys);
const AcpiInfo *acpi_info(void);
