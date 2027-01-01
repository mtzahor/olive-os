#include "netd.h"

/* Strict X.509 v3 DER parser, RFC 6125 hostname matcher, chain validator,
 * and RFC 8446 CertificateVerify verifier. Fails closed on any ambiguity. */

typedef struct {
    const u8 *buf;
    usize     pos;
    usize     end;
} DerCur;

typedef struct {
    u8        tag;
    const u8 *raw;
    usize     raw_len;
    const u8 *data;
    usize     len;
} DerTlv;

static bool der_read(DerCur *c, DerTlv *out) {
    if (!c || !out || c->pos >= c->end) return false;
    const u8 *start = c->buf + c->pos;
    u8 tag = c->buf[c->pos++];
    /* Reject indefinite/multi-byte tags beyond 1 byte for strict simplicity on primitive/constructed X.509 */
    if ((tag & 0x1FU) == 0x1FU) return false;
    if (c->pos >= c->end) return false;
    u8 lb = c->buf[c->pos++];
    if (lb == 0x80) return false; /* indefinite length forbidden in DER */
    usize len = 0;
    if (lb < 0x80) {
        len = lb;
    } else {
        u8 nbytes = (u8)(lb & 0x7FU);
        if (nbytes == 0 || nbytes > 4 || c->pos + nbytes > c->end) return false;
        /* Minimal DER length encoding check */
        if (c->buf[c->pos] == 0) return false;
        for (u8 i = 0; i < nbytes; i++) {
            len = (len << 8) | c->buf[c->pos++];
        }
        if (len < 0x80) return false;
    }
    if (len > c->end - c->pos) return false;
    out->tag = tag;
    out->raw = start;
    out->raw_len = (usize)((c->buf + c->pos + len) - start);
    out->data = c->buf + c->pos;
    out->len = len;
    c->pos += len;
    return true;
}

static bool der_at_end(const DerCur *c) {
    return c->pos == c->end;
}

static DerCur der_sub(const DerTlv *t) {
    DerCur sub = { t->data, 0, t->len };
    return sub;
}

static bool oid_eq(const DerTlv *t, const u8 *oid, usize oid_len) {
    return t->tag == 0x06 && t->len == oid_len && n_memcmp(t->data, oid, oid_len) == 0;
}

/* Standard OIDs (content bytes only) */
static const u8 OID_CN[]             = { 0x55,0x04,0x03 };
static const u8 OID_RSA_ENC[]        = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x01 };
static const u8 OID_RSA_PKCS1_256[]  = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0b };
static const u8 OID_RSA_PKCS1_384[]  = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0c };
static const u8 OID_RSA_PKCS1_512[]  = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0d };
static const u8 OID_RSA_PSS[]        = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0a };
static const u8 OID_SHA256[]         = { 0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01 };
static const u8 OID_SHA384[]         = { 0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02 };
static const u8 OID_SHA512[]         = { 0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03 };
static const u8 OID_EC_PUBKEY[]      = { 0x2a,0x86,0x48,0xce,0x3d,0x02,0x01 };
static const u8 OID_CURVE_P256[]     = { 0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07 };
static const u8 OID_CURVE_P384[]     = { 0x2b,0x81,0x04,0x00,0x22 };
static const u8 OID_ECDSA_256[]      = { 0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x02 };
static const u8 OID_ECDSA_384[]      = { 0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x03 };
static const u8 OID_ED25519[]        = { 0x2b,0x65,0x70 };

static const u8 OID_EXT_KU[]         = { 0x55,0x1d,0x0f };
static const u8 OID_EXT_SAN[]        = { 0x55,0x1d,0x11 };
static const u8 OID_EXT_BC[]         = { 0x55,0x1d,0x13 };
static const u8 OID_EXT_EKU[]        = { 0x55,0x1d,0x25 };
/* Non-critical metadata extensions we safely skip if marked non-critical */
static const u8 OID_EKU_SERVER_AUTH[] = { 0x2b,0x06,0x01,0x05,0x05,0x07,0x03,0x01 };
static const u8 OID_EKU_ANY[]         = { 0x55,0x1d,0x25,0x00 };

static u8 parse_sig_alg(const DerTlv *seq) {
    if (seq->tag != 0x30) return X509_SIG_NONE;
    DerCur c = der_sub(seq);
    DerTlv oid;
    if (!der_read(&c, &oid) || oid.tag != 0x06) return X509_SIG_NONE;
    if (oid_eq(&oid, OID_RSA_PKCS1_256, sizeof(OID_RSA_PKCS1_256))) return X509_SIG_RSA_PKCS1_256;
    if (oid_eq(&oid, OID_RSA_PKCS1_384, sizeof(OID_RSA_PKCS1_384))) return X509_SIG_RSA_PKCS1_384;
    if (oid_eq(&oid, OID_RSA_PKCS1_512, sizeof(OID_RSA_PKCS1_512))) return X509_SIG_RSA_PKCS1_512;
    if (oid_eq(&oid, OID_ECDSA_256, sizeof(OID_ECDSA_256))) return X509_SIG_ECDSA_256;
    if (oid_eq(&oid, OID_ECDSA_384, sizeof(OID_ECDSA_384))) return X509_SIG_ECDSA_384;
    if (oid_eq(&oid, OID_ED25519, sizeof(OID_ED25519))) return X509_SIG_ED25519;
    if (oid_eq(&oid, OID_RSA_PSS, sizeof(OID_RSA_PSS))) {
        DerTlv params;
        if (!der_read(&c, &params) || params.tag != 0x30) return X509_SIG_NONE;
        DerCur pc = der_sub(&params);
        DerTlv ctx0;
        if (!der_read(&pc, &ctx0)) return X509_SIG_RSA_PSS_256;
        if (ctx0.tag == 0xA0) {
            DerCur hc = der_sub(&ctx0);
            DerTlv hseq, hoid;
            if (!der_read(&hc, &hseq) || hseq.tag != 0x30) return X509_SIG_NONE;
            DerCur hsc = der_sub(&hseq);
            if (!der_read(&hsc, &hoid)) return X509_SIG_NONE;
            if (oid_eq(&hoid, OID_SHA256, sizeof(OID_SHA256))) return X509_SIG_RSA_PSS_256;
            if (oid_eq(&hoid, OID_SHA384, sizeof(OID_SHA384))) return X509_SIG_RSA_PSS_384;
            if (oid_eq(&hoid, OID_SHA512, sizeof(OID_SHA512))) return X509_SIG_RSA_PSS_512;
        }
        return X509_SIG_NONE;
    }
    return X509_SIG_NONE;
}

static bool parse_digits(const u8 *p, usize n, u32 *out) {
    u32 v = 0;
    for (usize i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9') return false;
        v = v * 10U + (u32)(p[i] - '0');
    }
    *out = v;
    return true;
}

static bool is_leap(u32 y) {
    return (y % 4U == 0) && (y % 100U != 0 || y % 400U == 0);
}

static bool parse_x509_time(const DerTlv *t, u64 *out_epoch) {
    u32 year = 0, mon = 0, day = 0, hr = 0, mn = 0, sec = 0;
    const u8 *p = t->data;
    if (t->tag == 0x17 && t->len == 13 && p[12] == 'Z') {
        u32 y2 = 0;
        if (!parse_digits(p, 2, &y2) || !parse_digits(p + 2, 2, &mon) ||
            !parse_digits(p + 4, 2, &day) || !parse_digits(p + 6, 2, &hr) ||
            !parse_digits(p + 8, 2, &mn) || !parse_digits(p + 10, 2, &sec)) return false;
        year = (y2 >= 50U) ? (1900U + y2) : (2000U + y2);
    } else if (t->tag == 0x18 && t->len == 15 && p[14] == 'Z') {
        if (!parse_digits(p, 4, &year) || !parse_digits(p + 4, 2, &mon) ||
            !parse_digits(p + 6, 2, &day) || !parse_digits(p + 8, 2, &hr) ||
            !parse_digits(p + 10, 2, &mn) || !parse_digits(p + 12, 2, &sec)) return false;
    } else {
        return false;
    }
    if (year < 1970U || mon < 1U || mon > 12U || hr > 23U || mn > 59U || sec > 59U) return false;
    static const u8 mdays[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
    u32 max_d = mdays[mon - 1] + ((mon == 2 && is_leap(year)) ? 1U : 0U);
    if (day < 1U || day > max_d) return false;

    u64 days = 0;
    for (u32 y = 1970U; y < year; y++) days += is_leap(y) ? 366ULL : 365ULL;
    for (u32 m = 1U; m < mon; m++) {
        days += mdays[m - 1];
        if (m == 2 && is_leap(year)) days++;
    }
    days += (u64)(day - 1U);
    *out_epoch = days * 86400ULL + (u64)hr * 3600ULL + (u64)mn * 60ULL + (u64)sec;
    return true;
}

static void extract_cn_from_dn(const DerTlv *dn, char *cn_out, usize cn_cap) {
    if (!cn_out || cn_cap == 0) return;
    cn_out[0] = 0;
    if (dn->tag != 0x30) return;
    DerCur rdns = der_sub(dn);
    DerTlv rdn;
    while (der_read(&rdns, &rdn)) {
        if (rdn.tag != 0x31) continue;
        DerCur atvs = der_sub(&rdn);
        DerTlv atv;
        while (der_read(&atvs, &atv)) {
            if (atv.tag != 0x30) continue;
            DerCur ac = der_sub(&atv);
            DerTlv oid, val;
            if (!der_read(&ac, &oid) || !der_read(&ac, &val)) continue;
            if (oid_eq(&oid, OID_CN, sizeof(OID_CN)) &&
                (val.tag == 0x0C || val.tag == 0x13 || val.tag == 0x16) &&
                val.len > 0 && val.len < cn_cap) {
                n_memcpy(cn_out, val.data, val.len);
                cn_out[val.len] = 0;
            }
        }
    }
}

bool x509_parse_spki(const u8 *der, usize len, X509PubKey *out) {
    if (!der || !out || len == 0) return false;
    n_memset(out, 0, sizeof(*out));
    DerCur top = { der, 0, len };
    DerTlv spki;
    if (!der_read(&top, &spki) || spki.tag != 0x30 || !der_at_end(&top)) return false;

    DerCur c = der_sub(&spki);
    DerTlv alg_seq, bit_str;
    if (!der_read(&c, &alg_seq) || alg_seq.tag != 0x30) return false;
    if (!der_read(&c, &bit_str) || bit_str.tag != 0x03 || !der_at_end(&c)) return false;
    if (bit_str.len < 2 || bit_str.data[0] != 0x00) return false;
    const u8 *pk = bit_str.data + 1;
    usize pk_len = bit_str.len - 1;

    DerCur ac = der_sub(&alg_seq);
    DerTlv alg_oid;
    if (!der_read(&ac, &alg_oid)) return false;

    if (oid_eq(&alg_oid, OID_RSA_ENC, sizeof(OID_RSA_ENC))) {
        DerCur rc = { pk, 0, pk_len };
        DerTlv rseq, mod_t, exp_t;
        if (!der_read(&rc, &rseq) || rseq.tag != 0x30 || !der_at_end(&rc)) return false;
        DerCur ic = der_sub(&rseq);
        if (!der_read(&ic, &mod_t) || mod_t.tag != 0x02) return false;
        if (!der_read(&ic, &exp_t) || exp_t.tag != 0x02 || !der_at_end(&ic)) return false;
        if (mod_t.len == 0 || (mod_t.data[0] & 0x80U) != 0) return false;
        const u8 *nb = mod_t.data;
        usize nl = mod_t.len;
        if (nb[0] == 0x00) { nb++; nl--; }
        if (nl < 256 || nl > 512 || (nb[0] & 0x80U) == 0 || (nb[nl - 1] & 1U) == 0) return false;

        if (exp_t.len == 0 || exp_t.len > 8 || (exp_t.data[0] & 0x80U) != 0) return false;
        const u8 *eb = exp_t.data;
        usize el = exp_t.len;
        if (eb[0] == 0x00) { eb++; el--; }
        if (el == 0 || el > 8) return false;
        u64 ev = 0;
        for (usize i = 0; i < el; i++) ev = (ev << 8) | eb[i];
        if (ev < 3 || (ev & 1ULL) == 0) return false;

        out->type = X509_KEY_RSA;
        out->key_len = (u16)nl;
        out->rsa_e = ev;
        out->rsa_e_len = (u8)el;
        n_memcpy(out->key_data, nb, nl);
        return true;
    }

    if (oid_eq(&alg_oid, OID_EC_PUBKEY, sizeof(OID_EC_PUBKEY))) {
        DerTlv curve_oid;
        if (!der_read(&ac, &curve_oid) || !der_at_end(&ac)) return false;
        if (oid_eq(&curve_oid, OID_CURVE_P256, sizeof(OID_CURVE_P256))) {
            if (pk_len != 65 || pk[0] != 0x04) return false;
            out->type = X509_KEY_P256;
            out->key_len = 64;
            n_memcpy(out->key_data, pk + 1, 64);
            return true;
        }
        if (oid_eq(&curve_oid, OID_CURVE_P384, sizeof(OID_CURVE_P384))) {
            if (pk_len != 97 || pk[0] != 0x04) return false;
            out->type = X509_KEY_P384;
            out->key_len = 96;
            n_memcpy(out->key_data, pk + 1, 96);
            return true;
        }
        return false;
    }

    if (oid_eq(&alg_oid, OID_ED25519, sizeof(OID_ED25519))) {
        if (!der_at_end(&ac) || pk_len != 32) return false;
        out->type = X509_KEY_ED25519;
        out->key_len = 32;
        n_memcpy(out->key_data, pk, 32);
        return true;
    }

    return false;
}

static bool parse_extensions(const DerTlv *ext_ctx, X509Cert *out) {
    DerCur ec = der_sub(ext_ctx);
    DerTlv exts_seq;
    if (!der_read(&ec, &exts_seq) || exts_seq.tag != 0x30 || !der_at_end(&ec)) return false;
    DerCur list = der_sub(&exts_seq);
    DerTlv ext;
    while (der_read(&list, &ext)) {
        if (ext.tag != 0x30) return false;
        DerCur xc = der_sub(&ext);
        DerTlv oid, t1, val;
        if (!der_read(&xc, &oid) || oid.tag != 0x06) return false;
        if (!der_read(&xc, &t1)) return false;
        bool critical = false;
        if (t1.tag == 0x01) {
            if (t1.len != 1) return false;
            critical = (t1.data[0] != 0);
            if (!der_read(&xc, &val)) return false;
        } else {
            val = t1;
        }
        if (val.tag != 0x04 || !der_at_end(&xc)) return false;

        if (oid_eq(&oid, OID_EXT_BC, sizeof(OID_EXT_BC))) {
            DerCur bc = der_sub(&val);
            DerTlv seq;
            if (!der_read(&bc, &seq) || seq.tag != 0x30 || !der_at_end(&bc)) return false;
            out->has_bc = true;
            DerCur sc = der_sub(&seq);
            DerTlv f;
            if (der_read(&sc, &f)) {
                if (f.tag == 0x01) {
                    if (f.len != 1) return false;
                    out->is_ca = (f.data[0] != 0);
                    if (der_read(&sc, &f)) {
                        if (f.tag != 0x02 || f.len == 0 || f.len > 4 || (f.data[0] & 0x80U)) return false;
                        u32 pl = 0;
                        for (usize i = 0; i < f.len; i++) pl = (pl << 8) | f.data[i];
                        out->has_pathlen = true;
                        out->pathlen = pl;
                    }
                } else if (f.tag == 0x02) {
                    if (f.len == 0 || f.len > 4 || (f.data[0] & 0x80U)) return false;
                    u32 pl = 0;
                    for (usize i = 0; i < f.len; i++) pl = (pl << 8) | f.data[i];
                    out->has_pathlen = true;
                    out->pathlen = pl;
                } else {
                    return false;
                }
            }
            if (!der_at_end(&sc)) return false;
        } else if (oid_eq(&oid, OID_EXT_KU, sizeof(OID_EXT_KU))) {
            DerCur kc = der_sub(&val);
            DerTlv bs;
            if (!der_read(&kc, &bs) || bs.tag != 0x03 || bs.len < 2 || !der_at_end(&kc)) return false;
            u8 b0 = bs.data[1];
            out->has_ku = true;
            out->ku_digital_sig = (b0 & 0x80U) != 0;   /* bit 0 */
            out->ku_key_cert_sign = (b0 & 0x04U) != 0; /* bit 5 */
        } else if (oid_eq(&oid, OID_EXT_EKU, sizeof(OID_EXT_EKU))) {
            DerCur kc = der_sub(&val);
            DerTlv seq;
            if (!der_read(&kc, &seq) || seq.tag != 0x30 || !der_at_end(&kc)) return false;
            out->has_eku = true;
            DerCur sc = der_sub(&seq);
            DerTlv eoid;
            while (der_read(&sc, &eoid)) {
                if (eoid.tag != 0x06) return false;
                if (oid_eq(&eoid, OID_EKU_SERVER_AUTH, sizeof(OID_EKU_SERVER_AUTH)) ||
                    oid_eq(&eoid, OID_EKU_ANY, sizeof(OID_EKU_ANY))) {
                    out->eku_server_auth = true;
                }
            }
        } else if (oid_eq(&oid, OID_EXT_SAN, sizeof(OID_EXT_SAN))) {
            DerCur sc = der_sub(&val);
            DerTlv seq;
            if (!der_read(&sc, &seq) || seq.tag != 0x30 || !der_at_end(&sc)) return false;
            out->san_der = seq.data;
            out->san_der_len = seq.len;
            DerCur names = der_sub(&seq);
            DerTlv gn;
            while (der_read(&names, &gn)) {
                if (gn.tag == 0x82 && gn.len > 0 && gn.len < 256) { /* dNSName */
                    if (out->san_dns_count < X509_MAX_SAN_DNS) {
                        out->san_dns[out->san_dns_count] = (const char *)gn.data;
                        out->san_dns_len[out->san_dns_count] = (u16)gn.len;
                        out->san_dns_count++;
                    }
                } else if (gn.tag == 0x87 && gn.len == 4) { /* iPAddress (IPv4) */
                    if (out->san_ip_count < X509_MAX_SAN_IP) {
                        out->san_ip[out->san_ip_count++] = be32(gn.data);
                    }
                }
            }
        } else if (critical) {
            /* Fail closed on any unrecognized critical extension */
            return false;
        }
    }
    return true;
}

bool x509_parse_cert(const u8 *der, usize len, X509Cert *out) {
    if (!der || !out || len < 32) return false;
    n_memset(out, 0, sizeof(*out));
    out->raw_der = der;
    out->raw_len = len;

    DerCur top = { der, 0, len };
    DerTlv cert_seq;
    if (!der_read(&top, &cert_seq) || cert_seq.tag != 0x30 || !der_at_end(&top)) return false;

    DerCur cc = der_sub(&cert_seq);
    DerTlv tbs_seq, outer_alg, sig_bs;
    if (!der_read(&cc, &tbs_seq) || tbs_seq.tag != 0x30) return false;
    if (!der_read(&cc, &outer_alg) || outer_alg.tag != 0x30) return false;
    if (!der_read(&cc, &sig_bs) || sig_bs.tag != 0x03 || !der_at_end(&cc)) return false;
    if (sig_bs.len < 2 || sig_bs.data[0] != 0x00) return false;

    out->tbs_der = tbs_seq.raw;
    out->tbs_len = tbs_seq.raw_len;
    out->sig_bytes = sig_bs.data + 1;
    out->sig_len = sig_bs.len - 1;
    u8 outer_sig_alg = parse_sig_alg(&outer_alg);
    if (outer_sig_alg == X509_SIG_NONE) return false;

    DerCur tc = der_sub(&tbs_seq);
    DerTlv f;
    if (!der_read(&tc, &f)) return false;
    if (f.tag == 0xA0) {
        DerCur vc = der_sub(&f);
        DerTlv ver;
        if (!der_read(&vc, &ver) || ver.tag != 0x02 || ver.len != 1 || !der_at_end(&vc)) return false;
        if (ver.data[0] == 2) out->is_v3 = true;
        else if (ver.data[0] != 0 && ver.data[0] != 1) return false;
        if (!der_read(&tc, &f)) return false;
    }
    /* serialNumber */
    if (f.tag != 0x02) return false;
    /* inner signature AlgorithmIdentifier */
    DerTlv inner_alg;
    if (!der_read(&tc, &inner_alg) || inner_alg.tag != 0x30) return false;
    if (parse_sig_alg(&inner_alg) != outer_sig_alg) return false;
    out->sig_alg = outer_sig_alg;

    /* issuer */
    DerTlv issuer;
    if (!der_read(&tc, &issuer) || issuer.tag != 0x30) return false;
    out->issuer_dn = issuer.raw;
    out->issuer_dn_len = issuer.raw_len;

    /* validity */
    DerTlv validity, nb_t, na_t;
    if (!der_read(&tc, &validity) || validity.tag != 0x30) return false;
    DerCur vc = der_sub(&validity);
    if (!der_read(&vc, &nb_t) || !der_read(&vc, &na_t) || !der_at_end(&vc)) return false;
    if (!parse_x509_time(&nb_t, &out->not_before) || !parse_x509_time(&na_t, &out->not_after)) return false;
    if (out->not_before > out->not_after) return false;

    /* subject */
    DerTlv subject;
    if (!der_read(&tc, &subject) || subject.tag != 0x30) return false;
    out->subject_dn = subject.raw;
    out->subject_dn_len = subject.raw_len;
    extract_cn_from_dn(&subject, out->cn, sizeof(out->cn));

    /* subjectPublicKeyInfo */
    DerTlv spki;
    if (!der_read(&tc, &spki) || spki.tag != 0x30) return false;
    if (!x509_parse_spki(spki.raw, spki.raw_len, &out->pubkey)) return false;

    /* optional issuerUniqueID [1], subjectUniqueID [2], extensions [3] */
    while (der_read(&tc, &f)) {
        if (f.tag == 0xA1 || f.tag == 0xA2) continue;
        if (f.tag == 0xA3) {
            if (!out->is_v3) return false;
            if (!parse_extensions(&f, out)) return false;
        } else {
            return false;
        }
    }
    return true;
}

/* Strict RFC 6125 hostname / wildcard matching */
static bool match_dns_pattern(const char *pat, usize plen, const char *host, usize hlen) {
    if (plen == 0 || hlen == 0) return false;
    /* Strip single trailing dot if present on host */
    if (host[hlen - 1] == '.' && hlen > 1) hlen--;
    if (pat[plen - 1] == '.' && plen > 1) plen--;

    /* Check for wildcard: only allowed as complete leftmost label with >= 2 remaining labels */
    if (plen >= 2 && pat[0] == '*' && pat[1] == '.') {
        /* Reject any additional '*' in pattern */
        for (usize i = 2; i < plen; i++) {
            if (pat[i] == '*') return false;
        }
        const char *rest = pat + 1; /* starts with '.' */
        usize rlen = plen - 1;
        /* Count dots in rest: need at least 2 dots (e.g. ".example.com") */
        int dots = 0;
        for (usize i = 0; i < rlen; i++) {
            if (rest[i] == '.') dots++;
        }
        if (dots < 2) return false;
        /* First label in host must be non-empty and contain no dots */
        usize first_dot = 0;
        while (first_dot < hlen && host[first_dot] != '.') first_dot++;
        if (first_dot == 0 || first_dot >= hlen) return false;
        if (hlen - first_dot != rlen) return false;
        for (usize i = 0; i < rlen; i++) {
            char a = rest[i], b = host[first_dot + i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) return false;
        }
        return true;
    }

    /* Non-wildcard: reject '*' anywhere */
    if (plen != hlen) return false;
    for (usize i = 0; i < plen; i++) {
        if (pat[i] == '*') return false;
        char a = pat[i], b = host[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return false;
    }
    return true;
}

bool x509_verify_hostname(const X509Cert *leaf, const char *host) {
    if (!leaf || !host || !host[0]) return false;
    usize hlen = n_strlen(host);
    u32 ip = 0;
    if (net_parse_ipv4(host, &ip)) {
        if (leaf->san_der && leaf->san_der_len > 0) {
            DerCur names = { .buf = leaf->san_der, .pos = 0, .end = leaf->san_der_len };
            DerTlv gn;
            while (der_read(&names, &gn)) {
                if (gn.tag == 0x87 && gn.len == 4 && be32(gn.data) == ip) return true;
            }
            return false;
        }
        for (u32 i = 0; i < leaf->san_ip_count; i++) {
            if (leaf->san_ip[i] == ip) return true;
        }
        return false;
    }
    /* RFC 6125: if any dNSName SAN is present, match ONLY against SANs (no CN fallback) */
    if (leaf->san_der && leaf->san_der_len > 0) {
        bool saw_dns = false;
        DerCur names = { .buf = leaf->san_der, .pos = 0, .end = leaf->san_der_len };
        DerTlv gn;
        while (der_read(&names, &gn)) {
            if (gn.tag == 0x82 && gn.len > 0 && gn.len < 256) {
                saw_dns = true;
                if (match_dns_pattern((const char *)gn.data, gn.len, host, hlen)) return true;
            }
        }
        if (saw_dns) return false;
    } else if (leaf->san_dns_count > 0) {
        for (u32 i = 0; i < leaf->san_dns_count; i++) {
            if (match_dns_pattern(leaf->san_dns[i], leaf->san_dns_len[i], host, hlen)) {
                return true;
            }
        }
        return false;
    }
    if (leaf->cn[0]) {
        return match_dns_pattern(leaf->cn, n_strlen(leaf->cn), host, hlen);
    }
    return false;
}

bool x509_verify_cert_sig(const X509Cert *cert, const X509PubKey *ik) {
    if (!cert || !ik) return false;
    u8 digest[64];
    switch (cert->sig_alg) {
    case X509_SIG_RSA_PKCS1_256:
        if (ik->type != X509_KEY_RSA) return false;
        sha256_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return rsa_pkcs1_verify(ik->key_data, ik->key_len, ik->rsa_e,
                                cert->sig_bytes, cert->sig_len, HASH_ID_SHA256, digest, 32);
    case X509_SIG_RSA_PKCS1_384:
        if (ik->type != X509_KEY_RSA) return false;
        sha384_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return rsa_pkcs1_verify(ik->key_data, ik->key_len, ik->rsa_e,
                                cert->sig_bytes, cert->sig_len, HASH_ID_SHA384, digest, 48);
    case X509_SIG_RSA_PKCS1_512:
        if (ik->type != X509_KEY_RSA) return false;
        sha512_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return rsa_pkcs1_verify(ik->key_data, ik->key_len, ik->rsa_e,
                                cert->sig_bytes, cert->sig_len, HASH_ID_SHA512, digest, 64);
    case X509_SIG_RSA_PSS_256:
        if (ik->type != X509_KEY_RSA) return false;
        sha256_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return rsa_pss_verify(ik->key_data, ik->key_len, ik->rsa_e,
                              cert->sig_bytes, cert->sig_len, HASH_ID_SHA256, digest, 32, false);
    case X509_SIG_RSA_PSS_384:
        if (ik->type != X509_KEY_RSA) return false;
        sha384_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return rsa_pss_verify(ik->key_data, ik->key_len, ik->rsa_e,
                              cert->sig_bytes, cert->sig_len, HASH_ID_SHA384, digest, 48, false);
    case X509_SIG_RSA_PSS_512:
        if (ik->type != X509_KEY_RSA) return false;
        sha512_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return rsa_pss_verify(ik->key_data, ik->key_len, ik->rsa_e,
                              cert->sig_bytes, cert->sig_len, HASH_ID_SHA512, digest, 64, false);
    case X509_SIG_ECDSA_256:
        if (ik->type != X509_KEY_P256) return false;
        sha256_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return ecdsa_p256_verify(ik->key_data, digest, cert->sig_bytes, cert->sig_len);
    case X509_SIG_ECDSA_384:
        if (ik->type != X509_KEY_P384) return false;
        sha384_oneshot(cert->tbs_der, cert->tbs_len, digest);
        return ecdsa_p384_verify(ik->key_data, digest, cert->sig_bytes, cert->sig_len);
    case X509_SIG_ED25519:
        if (ik->type != X509_KEY_ED25519 || cert->sig_len != 64) return false;
        return ed25519_verify(ik->key_data, cert->tbs_der, cert->tbs_len, cert->sig_bytes);
    default:
        return false;
    }
}

/* Static BSS workspace to keep Ring 3 stack tiny */
#define TLS_MAX_CHAIN_CERTS 8
static X509Cert g_chain_certs[TLS_MAX_CHAIN_CERTS];
static X509PubKey g_anchor_key;

static bool dn_eq(const u8 *a, usize alen, const u8 *b, usize blen) {
    return alen == blen && alen > 0 && n_memcmp(a, b, alen) == 0;
}

bool tls_verify_cert_chain(const u8 *body, usize body_len,
                           const char *host,
                           const TlsTrustAnchor *anchors, usize anchor_count,
                           u64 now_epoch,
                           X509PubKey *out_leaf_key,
                           char *cn_out, usize cn_cap,
                           char *err_out, usize err_cap) {
    if (cn_out && cn_cap) cn_out[0] = 0;
    if (!body || body_len < 4 || !host || !host[0] || !anchors || anchor_count == 0) {
        n_strcpy_lim(err_out, "Missing cert/host/trust store", err_cap);
        return false;
    }

    usize ctx_len = body[0];
    if (ctx_len + 4 > body_len) {
        n_strcpy_lim(err_out, "Truncated Certificate header", err_cap);
        return false;
    }
    usize off = ctx_len + 1;
    usize list_len = ((usize)body[off] << 16) | ((usize)body[off + 1] << 8) | body[off + 2];
    off += 3;
    if (list_len == 0 || off + list_len != body_len) {
        n_strcpy_lim(err_out, "Invalid Certificate list length", err_cap);
        return false;
    }

    usize end = off + list_len;
    u32 count = 0;
    while (off < end) {
        if (count >= TLS_MAX_CHAIN_CERTS) {
            n_strcpy_lim(err_out, "Certificate chain too long", err_cap);
            return false;
        }
        if (off + 3 > end) {
            n_strcpy_lim(err_out, "Truncated cert entry length", err_cap);
            return false;
        }
        usize clen = ((usize)body[off] << 16) | ((usize)body[off + 1] << 8) | body[off + 2];
        off += 3;
        if (clen == 0 || off + clen > end) {
            n_strcpy_lim(err_out, "Invalid cert entry length", err_cap);
            return false;
        }
        const u8 *cder = body + off;
        off += clen;
        if (off + 2 > end) {
            n_strcpy_lim(err_out, "Truncated cert extensions", err_cap);
            return false;
        }
        usize elen = be16(body + off);
        off += 2;
        if (off + elen > end) {
            n_strcpy_lim(err_out, "Invalid cert extensions length", err_cap);
            return false;
        }
        off += elen;

        if (!x509_parse_cert(cder, clen, &g_chain_certs[count])) {
            n_strcpy_lim(err_out, "Malformed or unsupported X.509 cert", err_cap);
            return false;
        }
        count++;
    }
    if (count == 0) {
        n_strcpy_lim(err_out, "Empty certificate chain", err_cap);
        return false;
    }

    const X509Cert *leaf = &g_chain_certs[0];
    if (cn_out && cn_cap) n_strcpy_lim(cn_out, leaf->cn, cn_cap);

    if (now_epoch < TLS_MIN_VALID_EPOCH) {
        n_strcpy_lim(err_out, "Missing or invalid wall-clock time for TLS", err_cap);
        return false;
    }
    if (now_epoch < leaf->not_before || now_epoch > leaf->not_after) {
        n_strcpy_lim(err_out, "Certificate expired or not yet valid", err_cap);
        return false;
    }
    if (leaf->has_eku && !leaf->eku_server_auth) {
        n_strcpy_lim(err_out, "Certificate missing serverAuth EKU", err_cap);
        return false;
    }
    if (leaf->has_ku && !leaf->ku_digital_sig) {
        n_strcpy_lim(err_out, "Certificate missing digitalSignature KU", err_cap);
        return false;
    }
    if (!x509_verify_hostname(leaf, host)) {
        n_strcpy_lim(err_out, "Certificate hostname mismatch", err_cap);
        return false;
    }

    bool visited[TLS_MAX_CHAIN_CERTS];
    n_memset(visited, 0, sizeof(visited));
    visited[0] = true;
    const X509Cert *cur = leaf;
    bool trusted = false;

    for (u32 depth = 0; depth < TLS_MAX_CHAIN_CERTS; depth++) {
        /* 1. Try anchoring cur directly in trust store */
        for (usize a = 0; a < anchor_count; a++) {
            if (!dn_eq(cur->issuer_dn, cur->issuer_dn_len,
                       anchors[a].subject_dn, anchors[a].subject_dn_len)) {
                continue;
            }
            if (!x509_parse_spki(anchors[a].spki, anchors[a].spki_len, &g_anchor_key)) {
                continue;
            }
            if (x509_verify_cert_sig(cur, &g_anchor_key)) {
                trusted = true;
                break;
            }
        }
        if (trusted) break;

        /* 2. Otherwise search intermediates for a valid CA issuer */
        const X509Cert *next = NULL;
        for (u32 i = 1; i < count; i++) {
            if (visited[i]) continue;
            const X509Cert *cand = &g_chain_certs[i];
            if (!dn_eq(cur->issuer_dn, cur->issuer_dn_len,
                       cand->subject_dn, cand->subject_dn_len)) {
                continue;
            }
            if (!cand->is_ca) continue;
            if (cand->has_pathlen && depth > cand->pathlen) continue;
            if (cand->has_ku && !cand->ku_key_cert_sign) continue;
            if (now_epoch < cand->not_before || now_epoch > cand->not_after) continue;
            if (x509_verify_cert_sig(cur, &cand->pubkey)) {
                visited[i] = true;
                next = cand;
                break;
            }
        }
        if (!next) {
            n_strcpy_lim(err_out, "Untrusted certificate chain", err_cap);
            return false;
        }
        cur = next;
    }

    if (!trusted) {
        n_strcpy_lim(err_out, "Certificate chain did not reach trust anchor", err_cap);
        return false;
    }
    if (out_leaf_key) n_memcpy(out_leaf_key, &leaf->pubkey, sizeof(*out_leaf_key));
    return true;
}

bool tls_verify_cert_verify(const u8 *cv_body, usize cv_len,
                            const u8 transcript_hash[32],
                            const X509PubKey *leaf_key,
                            char *err_out, usize err_cap) {
    if (!cv_body || cv_len < 4 || !transcript_hash || !leaf_key) {
        n_strcpy_lim(err_out, "Invalid CertificateVerify message", err_cap);
        return false;
    }
    u16 scheme = be16(cv_body);
    usize slen = be16(cv_body + 2);
    if (4 + slen != cv_len || slen == 0) {
        n_strcpy_lim(err_out, "Truncated CertificateVerify signature", err_cap);
        return false;
    }
    const u8 *sig = cv_body + 4;

    /* RFC 8446 Section 4.4.3 content: 64*0x20 || context || 0x00 || Transcript-Hash */
    static const char ctx_str[] = "TLS 1.3, server CertificateVerify";
    u8 msg[64 + 33 + 1 + 32];
    n_memset(msg, 0x20, 64);
    n_memcpy(msg + 64, ctx_str, 33);
    msg[64 + 33] = 0x00;
    n_memcpy(msg + 64 + 34, transcript_hash, 32);

    u8 digest[64];
    bool ok = false;
    switch (scheme) {
    case 0x0403: /* ecdsa_secp256r1_sha256 */
        if (leaf_key->type != X509_KEY_P256) break;
        sha256_oneshot(msg, sizeof(msg), digest);
        ok = ecdsa_p256_verify(leaf_key->key_data, digest, sig, slen);
        break;
    case 0x0503: /* ecdsa_secp384r1_sha384 */
        if (leaf_key->type != X509_KEY_P384) break;
        sha384_oneshot(msg, sizeof(msg), digest);
        ok = ecdsa_p384_verify(leaf_key->key_data, digest, sig, slen);
        break;
    case 0x0804: /* rsa_pss_rsae_sha256 */
        if (leaf_key->type != X509_KEY_RSA) break;
        sha256_oneshot(msg, sizeof(msg), digest);
        ok = rsa_pss_verify(leaf_key->key_data, leaf_key->key_len, leaf_key->rsa_e,
                            sig, slen, HASH_ID_SHA256, digest, 32, true);
        break;
    case 0x0805: /* rsa_pss_rsae_sha384 */
        if (leaf_key->type != X509_KEY_RSA) break;
        sha384_oneshot(msg, sizeof(msg), digest);
        ok = rsa_pss_verify(leaf_key->key_data, leaf_key->key_len, leaf_key->rsa_e,
                            sig, slen, HASH_ID_SHA384, digest, 48, true);
        break;
    case 0x0807: /* ed25519 */
        if (leaf_key->type != X509_KEY_ED25519 || slen != 64) break;
        ok = ed25519_verify(leaf_key->key_data, msg, sizeof(msg), sig);
        break;
    default:
        /* Reject PKCS#1 v1.5 (0x0401) and all other schemes per RFC 8446 */
        n_strcpy_lim(err_out, "Disallowed CertificateVerify scheme", err_cap);
        return false;
    }

    if (!ok) {
        n_strcpy_lim(err_out, "CertificateVerify signature failed", err_cap);
        return false;
    }
    return true;
}
