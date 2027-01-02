#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "acpi_user.h"
#include "olive.h"

/* Host mock EC register banks (256 bytes each: legacy I/O EC and MMIO EC) */
static u8 g_ec[256];
static u8 g_ec_mmio[256];
static u32 g_mock_ramb = 0;
static u32 g_reg_calls = 0;
static u8  g_mock_reg = 0;
static u8  g_mock_locked = 0;
static u8  g_mock_mapped = 0;
static OliveAcpiEcIndexRegReq g_last_reg_req;
static u32 g_idx_calls = 0;
static OliveAcpiEcIndexReq g_last_idx_req;
static u32 g_map_calls = 0;
static OliveAcpiEcMapReq g_last_map_req;
static i64 g_mock_map_rc = OLIVE_OK;
static u32 g_lid_set_calls = 0;
static OliveAcpiLidMap g_last_lid_map;
static int g_pass = 0;
static int g_fail = 0;

static void mock_ec_reset(void) {
    g_reg_calls = 0;
    g_mock_reg = 0;
    g_mock_locked = 0;
    g_mock_mapped = 0;
    memset(&g_last_reg_req, 0, sizeof(g_last_reg_req));
    g_idx_calls = 0;
    memset(&g_last_idx_req, 0, sizeof(g_last_idx_req));
    g_map_calls = 0;
    memset(&g_last_map_req, 0, sizeof(g_last_map_req));
    g_mock_map_rc = OLIVE_OK;
}

static void check(int cond, const char *name) {
    if (cond) {
        g_pass++;
    } else {
        g_fail++;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

i64 sys_acpi_info(u32 cap, OliveAcpiInfo *out) { (void)cap; (void)out; return OLIVE_ERR_NOTFOUND; }
i64 sys_acpi_ctl(u32 cap, u32 op, u64 a1, u64 a2) {
    (void)cap;
    if (op == OLIVE_ACPI_OP_EC_READ) {
        if (a1 >= 256 || !a2) return OLIVE_ERR_INVAL;
        *(u8 *)(uintptr_t)a2 = g_ec[a1];
        return OLIVE_OK;
    }
    if (op == OLIVE_ACPI_OP_EC_MEM_READ) {
        if (a1 >= 256 || !a2) return OLIVE_ERR_INVAL;
        *(u8 *)(uintptr_t)a2 = g_ec_mmio[a1];
        return OLIVE_OK;
    }
    if (op == OLIVE_ACPI_OP_EC_INDEX_REG) {
        if (!a1) return OLIVE_ERR_INVAL;
        if (g_mock_locked || g_mock_reg) return OLIVE_ERR_BUSY;
        g_reg_calls++;
        memcpy(&g_last_reg_req, (const void *)(uintptr_t)a1, sizeof(g_last_reg_req));
        g_mock_reg = 1;
        return OLIVE_OK;
    }
    if (op == OLIVE_ACPI_OP_EC_LOCK) {
        g_mock_locked = 1;
        return OLIVE_OK;
    }
    if (op == OLIVE_ACPI_OP_EC_INDEX_READ) {
        if (!a1 || !a2) return OLIVE_ERR_INVAL;
        if (!g_mock_reg) return OLIVE_ERR_NOTFOUND;
        const OliveAcpiEcIndexReq *rq = (const OliveAcpiEcIndexReq *)(uintptr_t)a1;
        if (rq->space != g_last_reg_req.space ||
            rq->base_addr != g_last_reg_req.base_addr ||
            rq->eind_off != g_last_reg_req.eind_off ||
            rq->edat_off != g_last_reg_req.edat_off) {
            return OLIVE_ERR_ACCESS;
        }
        g_idx_calls++;
        memcpy(&g_last_idx_req, rq, sizeof(g_last_idx_req));
        *(u32 *)(uintptr_t)a2 = g_mock_ramb;
        return OLIVE_OK;
    }
    if (op == OLIVE_ACPI_OP_EC_MEM_MAP) {
        if (!a1) return OLIVE_ERR_INVAL;
        if (g_mock_locked || g_mock_mapped) return OLIVE_ERR_BUSY;
        g_map_calls++;
        memcpy(&g_last_map_req, (const void *)(uintptr_t)a1, sizeof(g_last_map_req));
        if (g_mock_map_rc == OLIVE_OK) g_mock_mapped = 1;
        return g_mock_map_rc;
    }
    if (op == OLIVE_ACPI_OP_LID_SET_MAP) {
        if (!a1) return OLIVE_ERR_INVAL;
        g_lid_set_calls++;
        memcpy(&g_last_lid_map, (const void *)(uintptr_t)a1, sizeof(g_last_lid_map));
        return OLIVE_OK;
    }
    if (op == OLIVE_ACPI_OP_PM_INFO) {
        if (!a1) return OLIVE_ERR_INVAL;
        OlivePmInfo *pm = (OlivePmInfo *)(uintptr_t)a1;
        memset(pm, 0, sizeof(*pm));
        pm->s2idle_supported = 1;
        pm->lid_state = OLIVE_LID_OPEN;
        pm->lid_policy = OLIVE_LID_ACT_SUSPEND;
        pm->lid_map = g_last_lid_map;
        return OLIVE_OK;
    }
    return OLIVE_ERR_NOTFOUND;
}
i64 sys_vmo_create(usize size) { (void)size; return OLIVE_ERR_NOMEM; }
i64 sys_vmo_map(u32 cap, u64 hint, u64 prot, u64 *out_va) { (void)cap; (void)hint; (void)prot; (void)out_va; return OLIVE_ERR_BADCAP; }
i64 sys_vmo_unmap(u64 va, usize size) { (void)va; (void)size; return OLIVE_OK; }
i64 sys_cap_close(u32 cap) { (void)cap; return OLIVE_OK; }

/* Helpers to assemble minimal valid AML bytecode */
typedef struct {
    u8 buf[8192];
    usize len;
} AmlBuf;

static void ab_u8(AmlBuf *b, u8 v) {
    if (b->len < sizeof(b->buf)) b->buf[b->len++] = v;
}

static void ab_bytes(AmlBuf *b, const void *p, usize n) {
    if (b->len + n <= sizeof(b->buf)) {
        memcpy(b->buf + b->len, p, n);
        b->len += n;
    }
}

static void ab_seg(AmlBuf *b, const char *s) {
    ab_bytes(b, s, 4);
}

/* Single-byte or 2-byte PkgLength (body_len excludes PkgLength size) */
static void ab_pkg_len(AmlBuf *b, usize body_len) {
    if (body_len + 1 <= 63) {
        ab_u8(b, (u8)(body_len + 1));
    } else {
        usize total = body_len + 2;
        ab_u8(b, (u8)(0x40U | (total & 0x0FU)));
        ab_u8(b, (u8)((total >> 4) & 0xFFU));
    }
}

static void ab_name_hid_eisa(AmlBuf *b, u32 eisa) {
    ab_u8(b, 0x08); /* NameOp */
    ab_seg(b, "_HID");
    ab_u8(b, 0x0C); /* DWordPrefix */
    ab_u8(b, (u8)(eisa & 0xFFU));
    ab_u8(b, (u8)((eisa >> 8) & 0xFFU));
    ab_u8(b, (u8)((eisa >> 16) & 0xFFU));
    ab_u8(b, (u8)((eisa >> 24) & 0xFFU));
}

static void ab_device(AmlBuf *b, const char *name, const u8 *body, usize body_len) {
    ab_u8(b, 0x5B);
    ab_u8(b, 0x82);
    ab_pkg_len(b, 4 + body_len);
    ab_seg(b, name);
    ab_bytes(b, body, body_len);
}

static void ab_opreg_ec(AmlBuf *b, const char *name, u8 offset, u8 length) {
    ab_u8(b, 0x5B);
    ab_u8(b, 0x80);
    ab_seg(b, name);
    ab_u8(b, 0x03); /* EmbeddedControl */
    if (offset == 0) ab_u8(b, 0x00);
    else { ab_u8(b, 0x0A); ab_u8(b, offset); }
    ab_u8(b, 0x0A);
    ab_u8(b, length);
}

static void ab_field_begin(AmlBuf *b, const char *reg, const u8 *items, usize items_len) {
    ab_u8(b, 0x5B);
    ab_u8(b, 0x81);
    ab_pkg_len(b, 4 + 1 + items_len);
    ab_seg(b, reg);
    ab_u8(b, 0x01); /* ByteAcc */
    ab_bytes(b, items, items_len);
}

static void ab_fskip(AmlBuf *b, u16 bits) {
    ab_u8(b, 0x00); /* ReservedField */
    if (bits <= 63) {
        ab_u8(b, (u8)bits);
    } else {
        ab_u8(b, (u8)(0x40U | (bits & 0x0FU)));
        ab_u8(b, (u8)((bits >> 4) & 0xFFU));
    }
}

static void ab_fname(AmlBuf *b, const char *seg, u8 bits) {
    ab_seg(b, seg);
    ab_u8(b, bits);
}

static void test_many_devs_and_scope(void) {
    AmlBuf aml;
    memset(&aml, 0, sizeof(aml));

    /* Emit 80 dummy devices before EC0 & BAT0 (previously > 48 dropped BAT0!) */
    for (int i = 0; i < 80; i++) {
        char nm[5] = { 'D', 'V', (char)('0' + (i / 10)), (char)('0' + (i % 10)), 0 };
        AmlBuf body;
        memset(&body, 0, sizeof(body));
        ab_device(&aml, nm, body.buf, body.len);
    }

    /* EC0 (PNP0C09 = 0x090CD041) & BAT0 (PNP0C0A = 0x0A0CD041) & AC0 (ACPI0003) inside Scope */
    AmlBuf ec_body, bat_body, ac_body, sc_body;
    memset(&ec_body, 0, sizeof(ec_body));
    memset(&bat_body, 0, sizeof(bat_body));
    memset(&ac_body, 0, sizeof(ac_body));
    memset(&sc_body, 0, sizeof(sc_body));

    ab_name_hid_eisa(&ec_body, 0x090CD041U);
    ab_name_hid_eisa(&bat_body, 0x0A0CD041U);
    /* AC0 string _HID */
    ab_u8(&ac_body, 0x08);
    ab_seg(&ac_body, "_HID");
    ab_u8(&ac_body, 0x0D);
    ab_bytes(&ac_body, "ACPI0003", 9);

    ab_device(&sc_body, "EC0_", ec_body.buf, ec_body.len);
    ab_device(&sc_body, "BAT0", bat_body.buf, bat_body.len);
    ab_device(&sc_body, "AC0_", ac_body.buf, ac_body.len);

    /* Scope (\LPCB) { ... } */
    ab_u8(&aml, 0x10);
    ab_pkg_len(&aml, 5 + sc_body.len);
    ab_u8(&aml, '\\');
    ab_seg(&aml, "LPCB");
    ab_bytes(&aml, sc_body.buf, sc_body.len);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);

    check(st.aml.dev_count >= 83, "80+ devices parsed without dropping tail");
    check(st.aml.has_battery == 1, "BAT0 PNP0C0A detected inside Scope after 80 devices");
    check(st.aml.has_ec == 1, "EC0 PNP0C09 detected");
    check(st.aml.has_ac == 1, "AC0 ACPI0003 detected");
}

static void test_named_ec_fields_cap(void) {
    AmlBuf aml, fl;
    memset(&aml, 0, sizeof(aml));
    memset(&fl, 0, sizeof(fl));
    memset(g_ec, 0, sizeof(g_ec));

    /* BAT0 device */
    AmlBuf bat;
    memset(&bat, 0, sizeof(bat));
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_device(&aml, "BAT0", bat.buf, bat.len);

    /* OperationRegion(ERAM, EmbeddedControl, 0x00, 0xFF) */
    ab_opreg_ec(&aml, "ERAM", 0x00, 0xFF);
    /* Field(ERAM): skip 0x10 bytes (128 bits), ACST:1, skip 7, B0ST:8, skip 0x9E*8, B0RC:16, B0FC:16 */
    ab_fskip(&fl, 16 * 8);
    ab_fname(&fl, "ACST", 1);      /* byte 0x10 bit 0 */
    ab_fskip(&fl, 7);
    ab_fname(&fl, "B0ST", 8);      /* byte 0x11 */
    ab_fskip(&fl, 0x9E * 8);       /* byte 0xB0 */
    ab_fname(&fl, "B0RC", 16);     /* byte 0xB0..0xB1 */
    ab_fname(&fl, "B0FC", 16);     /* byte 0xB2..0xB3 */
    ab_field_begin(&aml, "ERAM", fl.buf, fl.len);

    /* 3200 / 5000 = 64%, discharging */
    g_ec[0x10] = 0x00;
    g_ec[0x11] = 0x01; /* Discharging */
    g_ec[0xB0] = (u8)(3200 & 0xFF);
    g_ec[0xB1] = (u8)(3200 >> 8);
    g_ec[0xB2] = (u8)(5000 & 0xFF);
    g_ec[0xB3] = (u8)(5000 >> 8);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);

    UAcpiBattery b;
    uacpi_read_battery(1, &st, &b);
    check(b.has_battery == 1, "named EC: has_battery");
    check(b.pct_valid == 1 && b.pct == 64, "named EC: 3200/5000 == 64%");
    check(b.discharging == 1 && b.charging == 0, "named EC: discharging");
    check(b.cap_valid == 1 && b.rem_cap == 3200 && b.full_cap == 5000, "named EC: cap_valid");

    /* Switch to charging */
    g_ec[0x10] = 0x01;
    g_ec[0x11] = 0x02;
    uacpi_read_battery(1, &st, &b);
    check(b.charging == 1 && b.ac_online == 1, "named EC: charging & AC online");

    /* Bogus 0xFFFF must fail closed (pct_valid == 0) */
    g_ec[0xB0] = 0xFF; g_ec[0xB1] = 0xFF;
    g_ec[0xB2] = 0xFF; g_ec[0xB3] = 0xFF;
    uacpi_read_battery(1, &st, &b);
    check(b.pct_valid == 0, "named EC: 0xFFFF ignored safely");
}

static void test_method_dataflow_unknown_names(void) {
    AmlBuf aml, fl, mb;
    memset(&aml, 0, sizeof(aml));
    memset(&fl, 0, sizeof(fl));
    memset(&mb, 0, sizeof(mb));
    memset(g_ec, 0, sizeof(g_ec));

    AmlBuf bat;
    memset(&bat, 0, sizeof(bat));
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_device(&aml, "BAT0", bat.buf, bat.len);

    ab_opreg_ec(&aml, "XRAM", 0x00, 0xFF);
    ab_fskip(&fl, 0x40 * 8);
    ab_fname(&fl, "XST0", 8);   /* 0x40 */
    ab_fname(&fl, "XRC0", 16);  /* 0x41..0x42 */
    ab_fname(&fl, "XFC0", 16);  /* 0x43..0x44 */
    ab_field_begin(&aml, "XRAM", fl.buf, fl.len);

    /* Method (_BST, 0) { Store(XST0, Index(PBST, 0)); Store(XRC0, Index(PBST, 2)); } */
    ab_u8(&mb, 0x00); /* MethodFlags */
    ab_u8(&mb, 0x70); ab_seg(&mb, "XST0"); ab_u8(&mb, 0x88); ab_seg(&mb, "PBST"); ab_u8(&mb, 0x00);
    ab_u8(&mb, 0x70); ab_seg(&mb, "XRC0"); ab_u8(&mb, 0x88); ab_seg(&mb, "PBST"); ab_u8(&mb, 0x0A); ab_u8(&mb, 0x02);
    ab_u8(&aml, 0x14); ab_pkg_len(&aml, 4 + mb.len); ab_seg(&aml, "_BST"); ab_bytes(&aml, mb.buf, mb.len);

    /* Method (_BIF, 0) { Store(XFC0, Index(PBIF, 2)); } */
    memset(&mb, 0, sizeof(mb));
    ab_u8(&mb, 0x00);
    ab_u8(&mb, 0x70); ab_seg(&mb, "XFC0"); ab_u8(&mb, 0x88); ab_seg(&mb, "PBIF"); ab_u8(&mb, 0x0A); ab_u8(&mb, 0x02);
    ab_u8(&aml, 0x14); ab_pkg_len(&aml, 4 + mb.len); ab_seg(&aml, "_BIF"); ab_bytes(&aml, mb.buf, mb.len);

    /* 1500 / 4000 = 38% (rounded: (150000+2000)/4000 = 38) */
    g_ec[0x40] = 0x01; /* Discharging */
    g_ec[0x41] = (u8)(1500 & 0xFF); g_ec[0x42] = (u8)(1500 >> 8);
    g_ec[0x43] = (u8)(4000 & 0xFF); g_ec[0x44] = (u8)(4000 >> 8);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);

    UAcpiBattery b;
    uacpi_read_battery(1, &st, &b);
    check(b.pct_valid == 1 && b.pct == 38, "method dataflow: 1500/4000 == 38%");
    check(b.discharging == 1, "method dataflow: XST0 discharging");
}

static void test_split_pair_and_rsoc(void) {
    AmlBuf aml, fl;
    memset(&aml, 0, sizeof(aml));
    memset(&fl, 0, sizeof(fl));
    memset(g_ec, 0, sizeof(g_ec));

    AmlBuf bat;
    memset(&bat, 0, sizeof(bat));
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_device(&aml, "BAT0", bat.buf, bat.len);

    ab_opreg_ec(&aml, "EC0_", 0x00, 0xFF);
    ab_fskip(&fl, 0x20 * 8);
    ab_fname(&fl, "B0RL", 8);
    ab_fname(&fl, "B0RH", 8);
    ab_fname(&fl, "B0FL", 8);
    ab_fname(&fl, "B0FH", 8);
    ab_field_begin(&aml, "EC0_", fl.buf, fl.len);

    /* 2250 / 3000 = 75% */
    g_ec[0x20] = (u8)(2250 & 0xFF); g_ec[0x21] = (u8)(2250 >> 8);
    g_ec[0x22] = (u8)(3000 & 0xFF); g_ec[0x23] = (u8)(3000 >> 8);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);

    UAcpiBattery b;
    uacpi_read_battery(1, &st, &b);
    check(b.pct_valid == 1 && b.pct == 75, "split pair: 2250/3000 == 75%");

    /* Direct RSOC test (zero full cap falls back to RSOC) */
    memset(&aml, 0, sizeof(aml));
    memset(&fl, 0, sizeof(fl));
    ab_device(&aml, "BAT0", bat.buf, bat.len);
    ab_opreg_ec(&aml, "EC0_", 0x00, 0xFF);
    ab_fskip(&fl, 0x50 * 8);
    ab_fname(&fl, "RSOC", 8);
    ab_field_begin(&aml, "EC0_", fl.buf, fl.len);
    g_ec[0x50] = 42;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);
    uacpi_read_battery(1, &st, &b);
    check(b.pct_valid == 1 && b.pct == 42, "direct RSOC == 42%");
}

static void test_false_field_op_in_buffer(void) {
    AmlBuf aml;
    memset(&aml, 0, sizeof(aml));

    /* Fake 0x5B 0x81 <huge 2-byte PkgLength=0x0100> with unregistered region name */
    ab_u8(&aml, 0x5B);
    ab_u8(&aml, 0x81);
    ab_u8(&aml, 0x40);
    ab_u8(&aml, 0x10); /* pkg_len = 256 bytes, must NOT jump over BAT0/AC0/LID0! */
    ab_seg(&aml, "NOPE");

    AmlBuf bat, ac, lid;
    memset(&bat, 0, sizeof(bat));
    memset(&ac, 0, sizeof(ac));
    memset(&lid, 0, sizeof(lid));
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_name_hid_eisa(&ac, 0x00000000U);
    ac.len = 0;
    ab_u8(&ac, 0x08); ab_seg(&ac, "_HID"); ab_u8(&ac, 0x0D); ab_bytes(&ac, "ACPI0003", 9);
    ab_name_hid_eisa(&lid, 0x0D0CD041U);

    ab_device(&aml, "BAT0", bat.buf, bat.len);
    ab_device(&aml, "AC0_", ac.buf, ac.len);
    ab_device(&aml, "LID0", lid.buf, lid.len);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);

    check(st.aml.has_battery == 1, "false 0x5B 0x81 does not skip BAT0");
    check(st.aml.has_ac == 1, "false 0x5B 0x81 does not skip AC0");
    check(st.aml.has_lid == 1, "false 0x5B 0x81 does not skip LID0");
}

static void test_many_ec_fields(void) {
    AmlBuf aml, fl;
    memset(&aml, 0, sizeof(aml));
    memset(&fl, 0, sizeof(fl));
    memset(g_ec, 0, sizeof(g_ec));

    AmlBuf bat;
    memset(&bat, 0, sizeof(bat));
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_device(&aml, "BAT0", bat.buf, bat.len);

    ab_opreg_ec(&aml, "EC0_", 0x00, 0xFF);
    /* Emit 160 dummy 1-bit fields (20 bytes) before battery fields */
    for (int i = 0; i < 160; i++) {
        char nm[5] = {
            'F',
            (char)('A' + (i / 26)),
            (char)('A' + (i % 26)),
            (char)('0' + (i % 10)),
            0,
        };
        ab_fname(&fl, nm, 1);
    }
    /* Byte offset is 20 (0x14): ACST:8 (0x14), B0RC:16 (0x15..0x16), B0FC:16 (0x17..0x18) */
    ab_fname(&fl, "ACST", 8);
    ab_fname(&fl, "B0RC", 16);
    ab_fname(&fl, "B0FC", 16);
    ab_field_begin(&aml, "EC0_", fl.buf, fl.len);

    g_ec[0x14] = 0x00; /* AC offline */
    g_ec[0x15] = (u8)(2000 & 0xFF); g_ec[0x16] = (u8)(2000 >> 8);
    g_ec[0x17] = (u8)(4000 & 0xFF); g_ec[0x18] = (u8)(4000 >> 8);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);

    UAcpiBattery b;
    uacpi_read_battery(1, &st, &b);
    check(st.aml.ec_field_count >= 163, "160+ EC fields parsed without truncation");
    check(b.pct_valid == 1 && b.pct == 50, "field #161+ battery read: 2000/4000 == 50%");
    check(b.ac_online == 0, "field #160 ACST offline");
}

static void test_out_of_order_local_deref_and_psr(void) {
    AmlBuf aml, fl, mb;
    memset(&aml, 0, sizeof(aml));
    memset(&fl, 0, sizeof(fl));
    memset(&mb, 0, sizeof(mb));
    memset(g_ec, 0, sizeof(g_ec));

    /* Place _BST, _BIF, and _PSR BEFORE OperationRegion/Field (2-pass scan!) */
    /* _BST: Store(ZRC0, Local0); Store(Local0, DerefOf(Index(PBST, 2))) */
    ab_u8(&mb, 0x00);
    ab_u8(&mb, 0x70); ab_seg(&mb, "ZRC0"); ab_u8(&mb, 0x60); /* Local0 */
    ab_u8(&mb, 0x70); ab_u8(&mb, 0x60); ab_u8(&mb, 0x83); ab_u8(&mb, 0x88); ab_seg(&mb, "PBST"); ab_u8(&mb, 0x0A); ab_u8(&mb, 0x02);
    ab_u8(&aml, 0x14); ab_pkg_len(&aml, 4 + mb.len); ab_seg(&aml, "_BST"); ab_bytes(&aml, mb.buf, mb.len);

    memset(&mb, 0, sizeof(mb));
    ab_u8(&mb, 0x00);
    ab_u8(&mb, 0x70); ab_seg(&mb, "ZFC0"); ab_u8(&mb, 0x88); ab_seg(&mb, "PBIF"); ab_u8(&mb, 0x0A); ab_u8(&mb, 0x02);
    ab_u8(&aml, 0x14); ab_pkg_len(&aml, 4 + mb.len); ab_seg(&aml, "_BIF"); ab_bytes(&aml, mb.buf, mb.len);

    /* _PSR checks ECOK guard first, then returns ZAC0 */
    memset(&mb, 0, sizeof(mb));
    ab_u8(&mb, 0x00);
    ab_u8(&mb, 0xA0); ab_u8(&mb, 0x09); ab_seg(&mb, "ECOK"); ab_u8(&mb, 0xA4); ab_seg(&mb, "ZAC0");
    ab_u8(&aml, 0x14); ab_pkg_len(&aml, 4 + mb.len); ab_seg(&aml, "_PSR"); ab_bytes(&aml, mb.buf, mb.len);

    /* Now declare BAT0 + OperationRegion + Field AFTER the methods */
    AmlBuf bat;
    memset(&bat, 0, sizeof(bat));
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_device(&aml, "BAT0", bat.buf, bat.len);

    ab_opreg_ec(&aml, "ERAM", 0x00, 0xFF);
    ab_fskip(&fl, 0x30 * 8);
    ab_fname(&fl, "ECOK", 1);
    ab_fname(&fl, "ZAC0", 1);
    ab_fskip(&fl, 6);
    ab_fname(&fl, "ZRC0", 16);
    ab_fname(&fl, "ZFC0", 16);
    ab_field_begin(&aml, "ERAM", fl.buf, fl.len);

    g_ec[0x30] = 0x01; /* ECOK=1, ZAC0=0 (unplugged!) */
    g_ec[0x31] = (u8)(4000 & 0xFF); g_ec[0x32] = (u8)(4000 >> 8);
    g_ec[0x33] = (u8)(4000 & 0xFF); g_ec[0x34] = (u8)(4000 >> 8);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    st.info.preferred_pm_profile = 2; /* Mobile */
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);

    UAcpiBattery b;
    uacpi_read_battery(1, &st, &b);
    check(b.pct_valid == 1 && b.pct == 100, "2-pass Local0+DerefOf: 4000/4000 == 100%");
    check(b.ac_online == 0, "unplugged at 100% with _PSR skipping ECOK reports ac_online==0");
    check(strcmp(b.status_text, "On Battery") == 0, "unplugged at 100% reports 'On Battery'");
}

static void test_method_hid_and_cid_pkg(void) {
    AmlBuf aml, bat, ac;
    memset(&aml, 0, sizeof(aml));
    memset(&bat, 0, sizeof(bat));
    memset(&ac, 0, sizeof(ac));

    /* Method (_HID, 0) { Return (EisaId("PNP0C0A")) } */
    ab_u8(&bat, 0x14);
    ab_pkg_len(&bat, 4 + 1 + 1 + 5);
    ab_seg(&bat, "_HID");
    ab_u8(&bat, 0x00);
    ab_u8(&bat, 0xA4); /* ReturnOp */
    ab_u8(&bat, 0x0C); /* DWordPrefix */
    ab_u8(&bat, 0x41); ab_u8(&bat, 0xD0); ab_u8(&bat, 0x0C); ab_u8(&bat, 0x0A);
    ab_device(&aml, "BAT1", bat.buf, bat.len);

    /* Name (_CID, Package(1) { "ACPI0003" }) */
    ab_u8(&ac, 0x08);
    ab_seg(&ac, "_CID");
    ab_u8(&ac, 0x12);
    ab_pkg_len(&ac, 1 + 10);
    ab_u8(&ac, 1); /* num_elem */
    ab_u8(&ac, 0x0D);
    ab_bytes(&ac, "ACPI0003", 9);
    ab_device(&aml, "ADP1", ac.buf, ac.len);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);

    check(st.aml.has_battery == 1, "Method(_HID) returning EisaId PNP0C0A detected");
    check(st.aml.has_ac == 1, "Name(_CID, Package{'ACPI0003'}) detected");
}

static void test_mobile_unknown_vs_desktop_ac(void) {
    UAcpiState st;
    UAcpiBattery b;

    /* Mobile profile without PNP0C0A and unmapped EC must NOT claim AC Power */
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 1;
    st.info.preferred_pm_profile = 2; /* Mobile */
    memset(g_ec, 0, sizeof(g_ec));
    uacpi_read_battery(1, &st, &b);
    check(b.ac_online == 0, "Mobile unmapped EC: ac_online==0 (never lies AC Power)");
    check(strcmp(b.status_text, "Power Unknown") == 0, "Mobile unmapped EC: status=='Power Unknown'");

    /* Desktop/QEMU profile without PNP0C0A still reports AC Power */
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_present = 0;
    st.info.preferred_pm_profile = 0;
    uacpi_read_battery(1, &st, &b);
    check(b.ac_online == 1, "Desktop/QEMU: ac_online==1");
    check(strcmp(b.status_text, "AC Power") == 0, "Desktop/QEMU: status=='AC Power'");
}

typedef struct {
    char buf[16384];
    size_t len;
} BdCap;

static void bd_capture(void *ctx, const char *line) {
    BdCap *c = (BdCap *)ctx;
    size_t n = strlen(line);
    if (c->len + n + 2 <= sizeof(c->buf)) {
        memcpy(c->buf + c->len, line, n);
        c->len += n;
        c->buf[c->len++] = '\n';
        c->buf[c->len] = 0;
    }
}

static void test_stray_5b_before_opreg(void) {
    AmlBuf aml, ec;
    memset(&aml, 0, sizeof(aml));
    memset(&ec, 0, sizeof(ec));
    /* Stray 0x5B byte right before OperationRegion(ERAM, EmbeddedControl, 0, 0xFF) */
    ab_u8(&ec, 0x5B);
    ab_opreg_ec(&ec, "ERAM", 0, 0xFF);
    ab_device(&aml, "EC0_", ec.buf, ec.len);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    check(st.aml.ec_region_count == 1, "stray 0x5B before 0x5B 0x80 does not skip OperationRegion");
}

static void test_batdebug_aml(void) {
    AmlBuf aml, ec, bat, items, mbody;
    memset(&aml, 0, sizeof(aml));
    memset(&ec, 0, sizeof(ec));
    memset(&bat, 0, sizeof(bat));
    memset(&items, 0, sizeof(items));
    memset(&mbody, 0, sizeof(mbody));

    /* EC0 with PNP0C09 + SysMem/SysIO/GSB/OEM OperationRegions + Field + IndexField */
    ab_name_hid_eisa(&ec, 0x090CD041U);
    /* SystemMemory ERAM @ 0xFE000000 len 0x100 */
    ab_u8(&ec, 0x5B); ab_u8(&ec, 0x80); ab_seg(&ec, "ERAM"); ab_u8(&ec, 0x00);
    ab_u8(&ec, 0x0C); ab_u8(&ec, 0x00); ab_u8(&ec, 0x00); ab_u8(&ec, 0x00); ab_u8(&ec, 0xFE);
    ab_u8(&ec, 0x0B); ab_u8(&ec, 0x00); ab_u8(&ec, 0x01);
    /* SystemIO ECIO @ 0x62 len 8 */
    ab_u8(&ec, 0x5B); ab_u8(&ec, 0x80); ab_seg(&ec, "ECIO"); ab_u8(&ec, 0x01);
    ab_u8(&ec, 0x0A); ab_u8(&ec, 0x62); ab_u8(&ec, 0x0A); ab_u8(&ec, 0x08);
    /* GenericSerialBus I2CR @ 0 len 0x40 */
    ab_u8(&ec, 0x5B); ab_u8(&ec, 0x80); ab_seg(&ec, "I2CR"); ab_u8(&ec, 0x09);
    ab_u8(&ec, 0x00); ab_u8(&ec, 0x0A); ab_u8(&ec, 0x40);
    /* OEM space OEMR @ 0 len 0x10 */
    ab_u8(&ec, 0x5B); ab_u8(&ec, 0x80); ab_seg(&ec, "OEMR"); ab_u8(&ec, 0xFF);
    ab_u8(&ec, 0x00); ab_u8(&ec, 0x0A); ab_u8(&ec, 0x10);
    /* PCI_Config PCIR @ 0 len 0x100 (MUST be counted in histogram, NOT emitted!) */
    ab_u8(&ec, 0x5B); ab_u8(&ec, 0x80); ab_seg(&ec, "PCIR"); ab_u8(&ec, 0x02);
    ab_u8(&ec, 0x00); ab_u8(&ec, 0x0B); ab_u8(&ec, 0x00); ab_u8(&ec, 0x01);
    /* Field(ERAM) with B0RC */
    ab_fname(&items, "B0RC", 16);
    ab_fname(&items, "B0ST", 8);
    ab_field_begin(&ec, "ERAM", items.buf, items.len);
    /* Field(PCIR) with DVID (MUST NOT be emitted!) */
    {
        AmlBuf pitems;
        memset(&pitems, 0, sizeof(pitems));
        ab_fname(&pitems, "DVID", 16);
        ab_field_begin(&ec, "PCIR", pitems.buf, pitems.len);
    }
    /* IndexField(IDX0, DAT0) with IXBT */
    ab_u8(&ec, 0x5B); ab_u8(&ec, 0x86);
    ab_pkg_len(&ec, 4 + 4 + 1 + 5);
    ab_seg(&ec, "IDX0"); ab_seg(&ec, "DAT0"); ab_u8(&ec, 0x01);
    ab_fname(&ec, "IXBT", 8);
    ab_device(&aml, "EC0_", ec.buf, ec.len);

    /* BAT0 with PNP0C0A + Method(_BST) referencing B0RC/B0ST */
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_u8(&mbody, 0x70); ab_seg(&mbody, "B0RC"); ab_u8(&mbody, 0x60);
    ab_u8(&mbody, 0x70); ab_seg(&mbody, "B0ST"); ab_u8(&mbody, 0x61);
    ab_u8(&mbody, 0xA4); ab_u8(&mbody, 0x60);
    ab_u8(&bat, 0x14);
    ab_pkg_len(&bat, 4 + 1 + mbody.len);
    ab_seg(&bat, "_BST"); ab_u8(&bat, 0x00);
    ab_bytes(&bat, mbody.buf, mbody.len);
    ab_device(&aml, "BAT0", bat.buf, bat.len);

    static BdCap cap;
    memset(&cap, 0, sizeof(cap));
    uacpi_batdebug_aml(aml.buf, aml.len, 0, "DSDT", bd_capture, &cap);

    check(strstr(cap.buf, "SysMem=1") != NULL, "batdebug histogram reports SysMem=1");
    check(strstr(cap.buf, "SysIO=1") != NULL, "batdebug histogram reports SysIO=1");
    check(strstr(cap.buf, "PCI=1") != NULL, "batdebug histogram reports PCI=1");
    check(strstr(cap.buf, "GSB=1") != NULL, "batdebug histogram reports GSB=1");
    check(strstr(cap.buf, "OEM=1") != NULL, "batdebug histogram reports OEM=1");
    check(strstr(cap.buf, "OpReg PCIR") == NULL && strstr(cap.buf, "Field PCIR") == NULL,
          "batdebug suppresses PCI_Config OpReg/Field spam");
    check(strstr(cap.buf, "OpReg ERAM") != NULL && strstr(cap.buf, "off=0xfe000000 len=0x0100") != NULL,
          "batdebug emits interesting SysMem ERAM with full 32-bit offset/len");
    check(strstr(cap.buf, "OpReg ECIO") != NULL, "batdebug emits SysIO ECIO");
    check(strstr(cap.buf, "OpReg I2CR") != NULL, "batdebug emits GSB I2CR");
    check(strstr(cap.buf, "OpReg OEMR") != NULL, "batdebug emits OEM OEMR");
    check(strstr(cap.buf, "IndexField idx=IDX0 data=DAT0") != NULL, "batdebug emits IndexField");
    check(strstr(cap.buf, "IXBT@0x00.0:8") != NULL, "batdebug emits IndexField member");
    check(strstr(cap.buf, "Field ERAM") != NULL && strstr(cap.buf, "B0RC@0x00.0:16") != NULL,
          "batdebug emits Field ERAM members");
    check(strstr(cap.buf, "Dev EC0 HID=PNP0C09") != NULL, "batdebug emits EC0 device");
    check(strstr(cap.buf, "Dev BAT0 HID=PNP0C0A") != NULL, "batdebug emits BAT0 device");
    check(strstr(cap.buf, "Method _BST") != NULL, "batdebug emits _BST method");
    check(strstr(cap.buf, "refs: B0RC B0ST") != NULL, "batdebug emits _BST refs");
    check(strstr(cap.buf, "hex: 70 42 30 52 43") != NULL, "batdebug emits _BST bytecode hex");
}

static void ab_mmio_put16(u32 off, u16 val) {
    g_ec_mmio[off] = (u8)(val & 0xFFU);
    g_ec_mmio[off + 1] = (u8)((val >> 8) & 0xFFU);
}

static void test_asus_ecw1_mmio_and_sbs(void) {
    /* Build synthetic ASUS ECW1 SystemMemory region + fields matching N150 DSDT */
    AmlBuf aml, ec, items, bat;
    memset(&aml, 0, sizeof(aml));
    memset(&ec, 0, sizeof(ec));
    memset(&items, 0, sizeof(items));
    memset(&bat, 0, sizeof(bat));

    /* OperationRegion(ECW1, SystemMemory, 0xFE000000, 0x0100) */
    ab_u8(&ec, 0x5B); ab_u8(&ec, 0x80); ab_seg(&ec, "ECW1"); ab_u8(&ec, 0x00);
    ab_u8(&ec, 0x0C); ab_u8(&ec, 0x00); ab_u8(&ec, 0x00); ab_u8(&ec, 0x00); ab_u8(&ec, 0xFE);
    ab_u8(&ec, 0x0B); ab_u8(&ec, 0x00); ab_u8(&ec, 0x01);

    /* Field(ECW1) { Offset(0x01), EPWS, 8, Offset(0x12), B0VL, 16, B0RC, 16, B0FC, 16, B0ST, 16, B0CC, 16, Offset(0x50), B0DC, 16 } */
    ab_u8(&items, 0x00); ab_u8(&items, 0x08); /* Offset(0x01) */
    ab_fname(&items, "EPWS", 8);
    /* currently at 0x02 (16 bits), skip to 0x12 (144 bits) -> 128 bits = 0x80 */
    ab_u8(&items, 0x00); ab_u8(&items, 0x40); ab_u8(&items, 0x08);
    ab_fname(&items, "B0VL", 16);
    ab_fname(&items, "B0RC", 16);
    ab_fname(&items, "B0FC", 16);
    ab_fname(&items, "B0ST", 16);
    ab_fname(&items, "B0CC", 16);
    /* currently at 0x1C (224 bits), skip to 0x50 (640 bits) -> 416 bits = 0x1A0 */
    ab_u8(&items, 0x00); ab_u8(&items, 0x40); ab_u8(&items, 0x1A);
    ab_fname(&items, "B0DC", 16);
    ab_field_begin(&ec, "ECW1", items.buf, items.len);
    ab_device(&aml, "EC0_", ec.buf, ec.len);

    /* BAT0 with PNP0C0A */
    ab_name_hid_eisa(&bat, 0x0A0CD041U);
    ab_device(&aml, "BAT0", bat.buf, bat.len);

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.preferred_pm_profile = 2; /* Mobile */
    st.info.ec_present = 0;           /* Legacy I/O EC absent / zero */
    st.info.ec_mmio_present = 1;
    st.info.ec_mmio_len = 256;
    st.info.ec_mmio_phys = 0xFE000000ULL;
    st.ec_mmio.present = 1;
    st.ec_mmio.len = 256;
    st.ec_mmio.phys = 0xFE000000ULL;
    memcpy(st.ec_mmio.region, "ECW1", 5);

    uacpi_aml_register_mmio_region(&st.aml, "ECW1");
    uacpi_aml_parse(aml.buf, aml.len, &st.aml);
    uacpi_resolve_bat_map(&st.aml);

    check(st.aml.ec_field_count >= 7, "asus ecw1 parsed >= 7 MMIO fields");
    check(st.aml.bat_map.rate_lo >= 0, "asus ecw1 mapped B0CC rate_lo");
    check(st.aml.bat_map.ac_bit >= 0, "asus ecw1 mapped EPWS ac_bit");

    UAcpiBattery b;
    memset(g_ec_mmio, 0, sizeof(g_ec_mmio));

    /* State 1: Unplugged discharging */
    g_ec_mmio[0x01] = 0x02;
    ab_mmio_put16(0x12, 11400);
    ab_mmio_put16(0x14, 2800);
    ab_mmio_put16(0x16, 4000);
    ab_mmio_put16(0x18, 0x00C0);
    ab_mmio_put16(0x1A, (u16)(i16)-850);
    uacpi_read_battery(1, &st, &b);
    check(b.ac_online == 0 && b.has_battery == 1, "sbs1 unplugged & present");
    check(b.discharging == 1 && b.charging == 0, "sbs1 discharging");
    check(b.pct_valid == 1 && b.pct == 70, "sbs1 pct==70");
    check(b.volt_valid == 1 && b.voltage_mv == 11400, "sbs1 volt==11400");
    check(strcmp(b.source, "BAT0 (EC MMIO)") == 0, "sbs1 source==BAT0 (EC MMIO)");

    char fbuf[512];
    uacpi_fmt_battery(&st, &b, fbuf, sizeof(fbuf));
    check(strstr(fbuf, "MMIO=0xfe000000 (ECW1)") != NULL, "fmt_battery shows MMIO phys and region");

    /* State 2: Plugged charging */
    g_ec_mmio[0x01] = 0x03;
    ab_mmio_put16(0x14, 3200);
    ab_mmio_put16(0x16, 4000);
    ab_mmio_put16(0x18, 0x0080);
    ab_mmio_put16(0x1A, 1200);
    uacpi_read_battery(1, &st, &b);
    check(b.ac_online == 1 && b.charging == 1 && b.discharging == 0, "sbs2 plugged charging");
    check(b.pct_valid == 1 && b.pct == 80, "sbs2 pct==80");

    /* State 3: Plugged full */
    g_ec_mmio[0x01] = 0x03;
    ab_mmio_put16(0x14, 4000);
    ab_mmio_put16(0x16, 4000);
    ab_mmio_put16(0x18, 0x00A0);
    ab_mmio_put16(0x1A, 0);
    uacpi_read_battery(1, &st, &b);
    check(b.ac_online == 1 && b.full == 1 && b.charging == 0 && b.discharging == 0, "sbs3 plugged full");
    check(b.pct_valid == 1 && b.pct == 100, "sbs3 pct==100");

    /* State 4: Unplugged at 100% */
    g_ec_mmio[0x01] = 0x02;
    ab_mmio_put16(0x14, 4000);
    ab_mmio_put16(0x16, 4000);
    ab_mmio_put16(0x18, 0x00C0);
    ab_mmio_put16(0x1A, (u16)(i16)-200);
    uacpi_read_battery(1, &st, &b);
    check(b.ac_online == 0 && b.discharging == 1 && b.charging == 0, "sbs4 unplugged 100% discharging");
    check(b.pct_valid == 1 && b.pct == 100, "sbs4 pct==100");
}

static void test_batdebug_excludes_vsec_keeps_ecw1_pecm(void) {
    AmlBuf aml;
    memset(&aml, 0, sizeof(aml));

    /* VSEC (MUST NOT be emitted - used to match bare "EC") */
    ab_u8(&aml, 0x5B); ab_u8(&aml, 0x80); ab_seg(&aml, "VSEC"); ab_u8(&aml, 0x00);
    ab_u8(&aml, 0x0C); ab_u8(&aml, 0x00); ab_u8(&aml, 0x00); ab_u8(&aml, 0x00); ab_u8(&aml, 0xFD);
    ab_u8(&aml, 0x0A); ab_u8(&aml, 0x10);

    /* PECM (MUST be emitted) */
    ab_u8(&aml, 0x5B); ab_u8(&aml, 0x80); ab_seg(&aml, "PECM"); ab_u8(&aml, 0x01);
    ab_u8(&aml, 0x0B); ab_u8(&aml, 0x50); ab_u8(&aml, 0x02);
    ab_u8(&aml, 0x0A); ab_u8(&aml, 0x02);

    /* ECW1 (MUST be emitted) */
    ab_u8(&aml, 0x5B); ab_u8(&aml, 0x80); ab_seg(&aml, "ECW1"); ab_u8(&aml, 0x00);
    ab_u8(&aml, 0x0C); ab_u8(&aml, 0x00); ab_u8(&aml, 0x00); ab_u8(&aml, 0x00); ab_u8(&aml, 0xFE);
    ab_u8(&aml, 0x0B); ab_u8(&aml, 0x00); ab_u8(&aml, 0x01);

    static BdCap cap;
    memset(&cap, 0, sizeof(cap));
    uacpi_batdebug_aml(aml.buf, aml.len, 0, "DSDT", bd_capture, &cap);

    check(strstr(cap.buf, "OpReg VSEC") == NULL, "batdebug excludes VSEC noise");
    check(strstr(cap.buf, "OpReg PECM") != NULL, "batdebug includes PECM");
    check(strstr(cap.buf, "OpReg ECW1") != NULL, "batdebug includes ECW1");
}

static void test_userspace_pecm_discovery(void) {
    /* 1. SystemIO PECM (0x0250) -> RAMB -> ECW1 at Add(RAMB, 0x00, Zero) */
    static const u8 k_io_pecm_aml[] = {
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
    g_mock_ramb = 0xFE000000U;
    mock_ec_reset();
    UAcpiEcMmio res;
    uacpi_discover_ec_mmio_aml(k_io_pecm_aml, sizeof(k_io_pecm_aml), 1, &res);
    check(g_reg_calls == 1 && g_last_reg_req.space == 1 &&
          g_last_reg_req.base_addr == 0x0250ULL, "pecm io registered before read");
    check(g_idx_calls == 1, "pecm io invoked EC_INDEX_READ once");
    check(g_last_idx_req.space == 1 && g_last_idx_req.base_addr == 0x0250ULL &&
          g_last_idx_req.eind_off == 0 && g_last_idx_req.edat_off == 1 &&
          g_last_idx_req.reg_off == 0xE0 && g_last_idx_req.count == 4,
          "pecm io index request matches AML");
    check(g_map_calls == 1 && g_last_map_req.phys_addr == 0xFE000000ULL &&
          g_last_map_req.length == 0x0100U, "pecm io invoked EC_MEM_MAP with resolved range");
    check(res.present == 1 && strcmp(res.region, "ECW1") == 0 &&
          res.phys == 0xFE000000ULL && res.len == 0x0100U, "pecm io discovered ECW1");

    /* Verify second registration, mismatched port read, and post-lock map are refused */
    {
        OliveAcpiEcIndexRegReq r2 = { 1, 0, 1, 0, 0, 0x0260ULL };
        check(sys_acpi_ctl(1, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&r2, 0) == OLIVE_ERR_BUSY,
              "second EC_INDEX_REG refused");
        OliveAcpiEcIndexReq bad_rd = { 1, 0, 1, 0xE0, 4, 0x0260ULL };
        u32 tmp = 0;
        check(sys_acpi_ctl(1, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)(uintptr_t)&bad_rd, (u64)(uintptr_t)&tmp) == OLIVE_ERR_ACCESS,
              "mismatched port EC_INDEX_READ refused");
        check(sys_acpi_ctl(1, OLIVE_ACPI_OP_EC_LOCK, 0, 0) == OLIVE_OK, "EC_LOCK ok");
        OliveAcpiEcMapReq m2 = { 0xFE001000ULL, 0x0100U, 0U };
        check(sys_acpi_ctl(1, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&m2, 0) == OLIVE_ERR_BUSY,
              "post-lock EC_MEM_MAP refused");
    }

    /* 2. SystemMemory PECM (0xFE010000) -> Add(RAMB, 0x40, Zero) */
    static const u8 k_mem_pecm_aml[] = {
        /* OperationRegion(PECM, SystemMemory, 0xFE010000, 2) */
        0x5B, 0x80, 'P', 'E', 'C', 'M', 0x00, 0x0C, 0x00, 0x00, 0x01, 0xFE, 0x0A, 0x02,
        /* Field(PECM, ByteAcc) { EIND, 8, EDAT, 8 } */
        0x5B, 0x81, 0x10, 'P', 'E', 'C', 'M', 0x11,
        'E', 'I', 'N', 'D', 0x08, 'E', 'D', 'A', 'T', 0x08,
        /* IndexField(EIND, EDAT, ByteAcc) { Offset(0xE0), RAMB, 32 } */
        0x5B, 0x86, 0x12, 'E', 'I', 'N', 'D', 'E', 'D', 'A', 'T', 0x01,
        0x00, 0x40, 0x70, 'R', 'A', 'M', 'B', 0x20,
        /* OperationRegion(ECW1, SystemMemory, Add(RAMB, 0x40, Zero), 0x0100) */
        0x5B, 0x80, 'E', 'C', 'W', '1', 0x00, 0x72, 'R', 'A', 'M', 'B', 0x0A, 0x40, 0x00,
        0x0B, 0x00, 0x01,
        /* Field(ECW1, ByteAcc) { B0RC, 16, B0FC, 16 } */
        0x5B, 0x81, 0x10, 'E', 'C', 'W', '1', 0x11,
        'B', '0', 'R', 'C', 0x10, 'B', '0', 'F', 'C', 0x10
    };
    mock_ec_reset();
    uacpi_discover_ec_mmio_aml(k_mem_pecm_aml, sizeof(k_mem_pecm_aml), 1, &res);
    check(g_reg_calls == 1 && g_last_reg_req.space == 0 &&
          g_last_reg_req.base_addr == 0xFE010000ULL, "pecm mem registered before read");
    check(g_idx_calls == 1 && g_last_idx_req.space == 0 &&
          g_last_idx_req.base_addr == 0xFE010000ULL, "pecm mem invoked EC_INDEX_READ");
    check(g_map_calls == 1 && g_last_map_req.phys_addr == 0xFE000040ULL,
          "pecm mem Add(RAMB, 0x40) resolved");
    check(res.present == 1 && res.phys == 0xFE000040ULL, "pecm mem discovered ECW1");

    /* 3. Kernel map rejection -> present stays 0 */
    mock_ec_reset();
    g_mock_map_rc = OLIVE_ERR_INVAL;
    uacpi_discover_ec_mmio_aml(k_io_pecm_aml, sizeof(k_io_pecm_aml), 1, &res);
    check(res.present == 0, "pecm map rejection leaves present=0");
    mock_ec_reset();
}

static void emit_noop(void *ctx, const char *line) {
    int *cnt = (int *)ctx;
    if (cnt && line && line[0]) (*cnt)++;
}

static void test_lid_aml_discovery(void) {
    UAcpiAmlSummary s;

    /* 1. Direct Return(LIDS) inside _LID method */
    static const u8 k_lid_direct[] = {
        /* OperationRegion(EC0_, EmbeddedControl, 0, 0x100) */
        0x5B, 0x80, 'E', 'C', '0', '_', 0x03, 0x00, 0x0B, 0x00, 0x01,
        /* Field(EC0_, ByteAcc) { Reserve(8), LIDS, 1 } -> pkg_len = 13 (0x0D) */
        0x5B, 0x81, 0x0D, 'E', 'C', '0', '_', 0x01,
        0x00, 0x08,
        'L', 'I', 'D', 'S', 0x01,
        /* Device(LID0) { Name(_HID, "PNP0C0D"), Method(_LID, 0) { Return(LIDS) } } */
        0x5B, 0x82, 0x1E, 'L', 'I', 'D', '0',
        0x08, '_', 'H', 'I', 'D', 0x0D, 'P', 'N', 'P', '0', 'C', '0', 'D', 0x00,
        0x14, 0x0B, '_', 'L', 'I', 'D', 0x00, 0xA4, 'L', 'I', 'D', 'S'
    };
    memset(&s, 0, sizeof(s));
    uacpi_aml_parse(k_lid_direct, sizeof(k_lid_direct), &s);
    check(s.has_lid == 1, "lid direct: has_lid=1");
    check(s.lid_map.lid_bit >= 0 && s.lid_map.from_method == 1 && s.lid_map.inverted == 0,
          "lid direct: resolved from _LID non-inverted");

    /* 2. Guarded Store(LIDS, Local0); Return(Local0) */
    static const u8 k_lid_local[] = {
        0x5B, 0x80, 'E', 'C', '0', '_', 0x03, 0x00, 0x0B, 0x00, 0x01,
        0x5B, 0x81, 0x10, 'E', 'C', '0', '_', 0x01,
        'E', 'C', 'O', 'K', 0x08, 'L', 'I', 'D', 'S', 0x01,
        0x14, 0x0E, '_', 'L', 'I', 'D', 0x00,
        0x70, 'L', 'I', 'D', 'S', 0x60,
        0xA4, 0x60
    };
    memset(&s, 0, sizeof(s));
    uacpi_aml_parse(k_lid_local, sizeof(k_lid_local), &s);
    check(s.lid_map.lid_bit >= 0 && strcmp(s.ec_fields[s.lid_map.lid_bit].name, "LIDS") == 0,
          "lid local: picked LIDS not ECOK");
    check(s.lid_map.inverted == 0 && s.lid_map.from_method == 1,
          "lid local: non-inverted _LID");

    /* 3. Inverted Return(LNot(LIDC)) */
    static const u8 k_lid_lnot[] = {
        0x5B, 0x80, 'E', 'C', '0', '_', 0x03, 0x00, 0x0B, 0x00, 0x01,
        0x5B, 0x81, 0x0B, 'E', 'C', '0', '_', 0x01,
        'L', 'I', 'D', 'C', 0x01,
        0x14, 0x0C, '_', 'L', 'I', 'D', 0x00, 0xA4, 0x92, 'L', 'I', 'D', 'C'
    };
    memset(&s, 0, sizeof(s));
    uacpi_aml_parse(k_lid_lnot, sizeof(k_lid_lnot), &s);
    check(s.lid_map.lid_bit >= 0 && s.lid_map.inverted == 1 && s.lid_map.from_method == 1,
          "lid LNot: inverted _LID detected");

    /* 4. Inverted XOr(LIDB, One, Local0); Return(Local0) */
    static const u8 k_lid_xor[] = {
        0x5B, 0x80, 'E', 'C', '0', '_', 0x03, 0x00, 0x0B, 0x00, 0x01,
        0x5B, 0x81, 0x0B, 'E', 'C', '0', '_', 0x01,
        'L', 'I', 'D', 'B', 0x01,
        0x14, 0x0F, '_', 'L', 'I', 'D', 0x00,
        0x7F, 'L', 'I', 'D', 'B', 0x01, 0x60,
        0xA4, 0x60
    };
    memset(&s, 0, sizeof(s));
    uacpi_aml_parse(k_lid_xor, sizeof(k_lid_xor), &s);
    check(s.lid_map.lid_bit >= 0 && s.lid_map.inverted == 1 && s.lid_map.from_method == 1,
          "lid XOr: inverted _LID detected");

    /* 5. EC MMIO (ECW1) lid field + sync to kernel + formatter + liddebug */
    memset(&s, 0, sizeof(s));
    uacpi_aml_register_mmio_region(&s, "ECW1");
    static const u8 k_lid_mmio[] = {
        0x5B, 0x81, 0x0D, 'E', 'C', 'W', '1', 0x01,
        0x00, 0x10, 'L', 'I', 'D', '0', 0x01,
        0x5B, 0x82, 0x12, 'L', 'I', 'D', 'X',
        0x08, '_', 'H', 'I', 'D', 0x0D, 'P', 'N', 'P', '0', 'C', '0', 'D', 0x00
    };
    uacpi_aml_parse(k_lid_mmio, sizeof(k_lid_mmio), &s);
    uacpi_resolve_bat_map(&s);
    check(s.has_lid == 1 && s.lid_map.lid_bit >= 0 && s.lid_map.from_method == 0,
          "lid heuristic fallback resolved LID0");
    check(s.ec_fields[s.lid_map.lid_bit].is_mmio == 1, "lid ECW1 marked is_mmio=1");

    UAcpiState st;
    memset(&st, 0, sizeof(st));
    st.info.valid = 1;
    st.info.ec_mmio_present = 1;
    st.info.ec_mmio_len = 0x100;
    st.aml = s;
    g_lid_set_calls = 0;
    check(uacpi_sync_lid_map_to_kernel(1, &st) && g_lid_set_calls == 1 &&
          g_last_lid_map.source == OLIVE_LID_SRC_EC_MMIO, "sync lid map EC MMIO to kernel");

    OlivePmInfo pm;
    memset(&pm, 0, sizeof(pm));
    check(uacpi_pm_get_info(1, &pm) && pm.s2idle_supported == 1, "pm_get_info ok");
    char pbuf[512];
    usize n = uacpi_fmt_pm(&pm, &st, pbuf, sizeof(pbuf));
    check(n > 0 && strstr(pbuf, "s2idle=yes") && strstr(pbuf, "ec-mmio"), "fmt_pm output");
    int emitted = 0;
    uacpi_liddebug(1, &st, emit_noop, &emitted);
    check(emitted >= 4, "liddebug emitted lines");
}

int main(void) {
    test_many_devs_and_scope();
    test_named_ec_fields_cap();
    test_method_dataflow_unknown_names();
    test_split_pair_and_rsoc();
    test_false_field_op_in_buffer();
    test_many_ec_fields();
    test_out_of_order_local_deref_and_psr();
    test_method_hid_and_cid_pkg();
    test_mobile_unknown_vs_desktop_ac();
    test_stray_5b_before_opreg();
    test_batdebug_aml();
    test_asus_ecw1_mmio_and_sbs();
    test_batdebug_excludes_vsec_keeps_ecw1_pecm();
    test_userspace_pecm_discovery();
    test_lid_aml_discovery();
    printf("[ACPI-TEST] %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
