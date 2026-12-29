#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "acpi_user.h"
#include "olive.h"

/* Host mock EC register bank (256 bytes) */
static u8 g_ec[256];
static int g_pass = 0;
static int g_fail = 0;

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
    printf("[ACPI-TEST] %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
