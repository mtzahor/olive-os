#pragma once

#include <olive/types.h>
#include <olive/acpi.h>

#define UACPI_MAX_DEVS       256U
#define UACPI_MAX_EC_REGIONS 16U
#define UACPI_MAX_EC_FIELDS  512U

#define UACPI_DEV_OTHER     0U
#define UACPI_DEV_BATTERY   1U
#define UACPI_DEV_AC        2U
#define UACPI_DEV_EC        3U
#define UACPI_DEV_PWRBTN    4U
#define UACPI_DEV_SLPBTN    5U
#define UACPI_DEV_LID       6U
#define UACPI_DEV_PCI_ROOT  7U
#define UACPI_DEV_THERMAL   8U
#define UACPI_DEV_INPUT_I2C 9U

typedef struct {
    char name[16];
    char hid[16];
    u32  kind;
    u8   is_thermal_zone;
    u8   is_power_res;
    u8   pad[2];
} UAcpiDevice;

typedef struct {
    char name[5];
    u8   is_mmio;
    u16  byte_off;
    u8   bit_off;
    u8   bit_len;
    u8   pad[2];
} UAcpiEcField;

typedef struct {
    i16 rsoc;
    i16 rem_lo;
    i16 rem_hi;
    i16 full_lo;
    i16 full_hi;
    i16 design_lo;
    i16 design_hi;
    i16 state;
    i16 chg_bit;
    i16 dischg_bit;
    i16 full_bit;
    i16 ac_bit;
    i16 volt_lo;
    i16 volt_hi;
    i16 rate_lo;
    i16 rate_hi;
} UAcpiBatMap;

typedef struct {
    i16  lid_bit;
    u8   inverted;
    u8   from_method;
    char dev_name[16];
} UAcpiLidMap;

typedef struct {
    u8 present;
    u8 typa;
    u8 typb;
    u8 pad;
} UAcpiSleepState;

typedef struct {
    UAcpiDevice     devs[UACPI_MAX_DEVS];
    u32             dev_count;
    u32             thermal_zones;
    u32             power_resources;
    u32             processors;
    u8              has_battery;
    u8              has_ac;
    u8              has_ec;
    u8              has_lid;
    char            ec_regions[UACPI_MAX_EC_REGIONS][5];
    u8              ec_region_base[UACPI_MAX_EC_REGIONS];
    u8              ec_region_is_mmio[UACPI_MAX_EC_REGIONS];
    u32             ec_region_count;
    UAcpiEcField    ec_fields[UACPI_MAX_EC_FIELDS];
    u32             ec_field_count;
    UAcpiBatMap     bat_map;
    UAcpiLidMap     lid_map;
    u8              bat_map_init;
    u8              pad_aml[3];
    UAcpiSleepState sleep[6]; /* S0..S5 */
    u32             aml_bytes_parsed;
    u32             tables_parsed;
} UAcpiAmlSummary;

typedef struct {
    u8   present;
    u8   pecm_space;   /* 0 = SysMem, 1 = SysIO, 0xFF = none */
    u16  len;
    u64  phys;
    u64  pecm_addr;
    u32  ramb_val;
    char region[5];
    u8   pad[3];
} UAcpiEcMmio;

typedef struct {
    OliveAcpiInfo      info;
    OliveAcpiTelemetry tel;
    UAcpiAmlSummary    aml;
    UAcpiEcMmio        ec_mmio;
} UAcpiState;

typedef struct {
    u8   ac_online;
    u8   has_battery;
    u8   charging;
    u8   discharging;
    u8   full;
    u8   pct_valid;
    u8   pct;          /* 0..100 when pct_valid */
    u8   has_ec;
    u8   has_ac_dev;
    u8   has_lid;
    u8   ec_status;
    u8   cap_valid;
    u16  rem_cap;
    u16  full_cap;
    u16  voltage_mv;
    u8   volt_valid;
    u8   pad;
    char source[24];
    char status_text[24];
    char diag_reg[32];
} UAcpiBattery;

typedef void (*UAcpiEmitFn)(void *ctx, const char *line);

void        uacpi_decode_eisa_id(u32 eisa, char out[8]);
void        uacpi_aml_parse(const u8 *aml, usize len, UAcpiAmlSummary *out);
void        uacpi_aml_register_mmio_region(UAcpiAmlSummary *out, const char reg_name[5]);
void        uacpi_aml_scan_methods(const u8 *aml, usize len, UAcpiAmlSummary *out);
void        uacpi_discover_ec_mmio_aml(const u8 *aml, usize len, u32 sysinfo_cap, UAcpiEcMmio *out);
bool        uacpi_init_register_ec(u32 sysinfo_cap, UAcpiEcMmio *out);
bool        uacpi_find_mcfg_base(u32 sysinfo_cap, const OliveAcpiInfo *info, u64 *out_base);
void        uacpi_resolve_bat_map(UAcpiAmlSummary *aml);
bool        uacpi_query(u32 sysinfo_cap, UAcpiState *out);
bool        uacpi_poll_power_button(u32 sysinfo_cap, OliveAcpiTelemetry *out_tel);
u32         uacpi_poll_buttons(u32 sysinfo_cap, OliveAcpiTelemetry *out_tel);
bool        uacpi_sync_lid_map_to_kernel(u32 sysinfo_cap, const UAcpiState *st);
bool        uacpi_pm_get_info(u32 sysinfo_cap, OlivePmInfo *out);
void        uacpi_read_battery(u32 sysinfo_cap, const UAcpiState *st, UAcpiBattery *out);
void        uacpi_batdebug_aml(const u8 *aml, usize len, u32 table_idx,
                               const char *table_label, UAcpiEmitFn emit, void *ctx);
void        uacpi_batdebug(u32 sysinfo_cap, const UAcpiState *st, UAcpiEmitFn emit, void *ctx);
void        uacpi_liddebug(u32 sysinfo_cap, const UAcpiState *st, UAcpiEmitFn emit, void *ctx);
const char *uacpi_profile_name(u8 profile);
const char *uacpi_dev_kind_name(u32 kind);
const char *uacpi_lid_state_name(u8 state);
const char *uacpi_lid_policy_name(u8 policy);
const char *uacpi_wake_reason_name(u32 reason);

usize uacpi_fmt_summary(const UAcpiState *st, char *buf, usize cap);
usize uacpi_fmt_pm(const OlivePmInfo *pm, const UAcpiState *st, char *buf, usize cap);
usize uacpi_fmt_tables(const OliveAcpiInfo *info, char *buf, usize cap);
usize uacpi_fmt_devices(const UAcpiAmlSummary *aml, char *buf, usize cap);
usize uacpi_fmt_thermal(const UAcpiState *st, char *buf, usize cap);
usize uacpi_fmt_battery(const UAcpiState *st, const UAcpiBattery *bat, char *buf, usize cap);
usize uacpi_fmt_hex_dump(const u8 *data, usize len, u32 base_off, char *buf, usize cap);
