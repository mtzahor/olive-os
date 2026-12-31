#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "acpi_user.h"
#include "olive.h"

/* Stubs so user/lib/acpi_user.c compiles unmodified on host */
i64 sys_acpi_info(u32 cap, OliveAcpiInfo *out) { (void)cap; (void)out; return OLIVE_ERR_NOTFOUND; }
i64 sys_acpi_ctl(u32 cap, u32 op, u64 a1, u64 a2) { (void)cap; (void)op; (void)a1; (void)a2; return OLIVE_ERR_NOTFOUND; }
i64 sys_vmo_create(usize size) { (void)size; return OLIVE_ERR_NOMEM; }
i64 sys_vmo_map(u32 cap, u64 hint, u64 prot, u64 *out_va) { (void)cap; (void)hint; (void)prot; (void)out_va; return OLIVE_ERR_BADCAP; }
i64 sys_vmo_unmap(u64 va, usize size) { (void)va; (void)size; return OLIVE_OK; }
i64 sys_cap_close(u32 cap) { (void)cap; return OLIVE_OK; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size >= 4) {
        u32 eisa = (u32)data[0] | ((u32)data[1] << 8) |
                   ((u32)data[2] << 16) | ((u32)data[3] << 24);
        char eid[8];
        uacpi_decode_eisa_id(eisa, eid);
        if (eid[7] != 0) abort();
    }

    UAcpiAmlSummary sum;
    memset(&sum, 0, sizeof(sum));
    uacpi_aml_parse(data, size, &sum);

    if (sum.dev_count > UACPI_MAX_DEVS) abort();
    for (u32 i = 0; i < sum.dev_count; i++) {
        if (sum.devs[i].name[15] != 0 || sum.devs[i].hid[15] != 0) abort();
    }
    if (sum.ec_region_count > UACPI_MAX_EC_REGIONS) abort();
    if (sum.ec_field_count > UACPI_MAX_EC_FIELDS) abort();
    for (u32 i = 0; i < sum.ec_field_count; i++) {
        if (sum.ec_fields[i].name[4] != 0) abort();
    }
    uacpi_resolve_bat_map(&sum);

    UAcpiEcMmio ec_mmio;
    uacpi_discover_ec_mmio_aml(data, size, 0, &ec_mmio);
    if (ec_mmio.region[4] != 0) abort();

    char out[2048];
    (void)uacpi_fmt_devices(&sum, out, sizeof(out));
    return 0;
}
