#!/usr/bin/env python3
"""Generate real OpenSSL X.509 DER cert chains & signatures for tests/test_tls_x509.c."""
from __future__ import annotations

import hashlib
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "tests" / "tls_test_vectors.h"

CV_TRANSCRIPT = hashlib.sha256(b"olive-tls-certificate-verify-test-transcript").digest()
CV_MSG = (b"\x20" * 64) + b"TLS 1.3, server CertificateVerify\x00" + CV_TRANSCRIPT


def run(cmd: list[str], cwd: Path) -> None:
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"cmd failed: {' '.join(cmd)}\n{r.stderr}")


def der_read_tlv(buf: bytes, off: int) -> tuple[int, int, int, int]:
    tag = buf[off]
    i = off + 1
    lb = buf[i]
    i += 1
    if lb < 0x80:
        length = lb
    else:
        n = lb & 0x7F
        length = int.from_bytes(buf[i:i + n], "big")
        i += n
    return tag, off, i, i + length


def extract_dn_spki(der: bytes) -> tuple[bytes, bytes]:
    _, _, cert_c, _ = der_read_tlv(der, 0)
    _, _, tbs_c, _ = der_read_tlv(der, cert_c)
    p = tbs_c
    if der[p] == 0xA0:
        _, _, _, p = der_read_tlv(der, p)
    for _ in range(4):  # serial, sigalg, issuer, validity
        _, _, _, p = der_read_tlv(der, p)
    _, sub_s, _, sub_e = der_read_tlv(der, p)
    _, spki_s, _, spki_e = der_read_tlv(der, sub_e)
    return der[sub_s:sub_e], der[spki_s:spki_e]


def fmt(name: str, data: bytes) -> str:
    lines = [f"static const u8 {name}[] = {{"]
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    return "\n".join(lines)


def make_ca_ext(path: Path, pathlen: int | None = None) -> None:
    bc = "critical,CA:TRUE" if pathlen is None else f"critical,CA:TRUE,pathlen:{pathlen}"
    path.write_text(
        f"basicConstraints={bc}\n"
        "keyUsage=critical,keyCertSign,cRLSign\n",
        encoding="utf-8",
    )


def make_leaf_ext(path: Path, san: str, eku: str = "serverAuth", extra: str = "") -> None:
    body = (
        "basicConstraints=CA:FALSE\n"
        "keyUsage=critical,digitalSignature\n"
        f"extendedKeyUsage={eku}\n"
    )
    if san:
        body += f"subjectAltName={san}\n"
    body += extra
    path.write_text(body, encoding="utf-8")


def main() -> int:
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "cv_msg.bin").write_bytes(CV_MSG)
        make_ca_ext(d / "ca.ext")
        make_ca_ext(d / "ca_p0.ext", pathlen=0)

        # ---- 1. ECDSA P-256 Root + Leaf ----
        run(["openssl", "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", "ec_root.key"], d)
        run(["openssl", "req", "-x509", "-new", "-key", "ec_root.key", "-sha256",
             "-days", "3650", "-subj", "/CN=Olive Test EC Root CA", "-out", "ec_root.pem",
             "-addext", "basicConstraints=critical,CA:TRUE",
             "-addext", "keyUsage=critical,keyCertSign,cRLSign"], d)
        run(["openssl", "x509", "-in", "ec_root.pem", "-outform", "DER", "-out", "ec_root.der"], d)

        make_leaf_ext(d / "ec_leaf.ext", "DNS:olive.test,DNS:*.sub.olive.test,IP:10.0.2.2")
        run(["openssl", "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", "ec_leaf.key"], d)
        run(["openssl", "req", "-new", "-key", "ec_leaf.key", "-subj", "/CN=olive.test", "-out", "ec_leaf.csr"], d)
        run(["openssl", "x509", "-req", "-in", "ec_leaf.csr", "-CA", "ec_root.pem", "-CAkey", "ec_root.key",
             "-CAcreateserial", "-out", "ec_leaf.pem", "-days", "3650", "-sha256", "-extfile", "ec_leaf.ext"], d)
        run(["openssl", "x509", "-in", "ec_leaf.pem", "-outform", "DER", "-out", "ec_leaf.der"], d)
        run(["openssl", "dgst", "-sha256", "-sign", "ec_leaf.key", "-out", "ec_cv.sig", "cv_msg.bin"], d)

        # Bad CN vs SAN (CN=olive.test, SAN=DNS:other.test)
        make_leaf_ext(d / "cn_san.ext", "DNS:other.test")
        run(["openssl", "req", "-new", "-key", "ec_leaf.key", "-subj", "/CN=olive.test", "-out", "cn_san.csr"], d)
        run(["openssl", "x509", "-req", "-in", "cn_san.csr", "-CA", "ec_root.pem", "-CAkey", "ec_root.key",
             "-CAcreateserial", "-out", "cn_san.pem", "-days", "3650", "-sha256", "-extfile", "cn_san.ext"], d)
        run(["openssl", "x509", "-in", "cn_san.pem", "-outform", "DER", "-out", "cn_san.der"], d)

        # ---- 2. RSA-2048 3-cert chain (Root -> Interm(pathlen=0) -> Leaf) ----
        run(["openssl", "genrsa", "-out", "rsa_root.key", "2048"], d)
        run(["openssl", "req", "-x509", "-new", "-key", "rsa_root.key", "-sha256",
             "-days", "3650", "-subj", "/CN=Olive Test RSA Root CA", "-out", "rsa_root.pem",
             "-addext", "basicConstraints=critical,CA:TRUE",
             "-addext", "keyUsage=critical,keyCertSign,cRLSign"], d)
        run(["openssl", "x509", "-in", "rsa_root.pem", "-outform", "DER", "-out", "rsa_root.der"], d)

        run(["openssl", "genrsa", "-out", "rsa_int.key", "2048"], d)
        run(["openssl", "req", "-new", "-key", "rsa_int.key", "-subj", "/CN=Olive Test RSA Interm", "-out", "rsa_int.csr"], d)
        run(["openssl", "x509", "-req", "-in", "rsa_int.csr", "-CA", "rsa_root.pem", "-CAkey", "rsa_root.key",
             "-CAcreateserial", "-out", "rsa_int.pem", "-days", "3650", "-sha256", "-extfile", "ca_p0.ext"], d)
        run(["openssl", "x509", "-in", "rsa_int.pem", "-outform", "DER", "-out", "rsa_int.der"], d)

        make_leaf_ext(d / "rsa_leaf.ext", "DNS:*.rsa.olive.test")
        run(["openssl", "genrsa", "-out", "rsa_leaf.key", "2048"], d)
        run(["openssl", "req", "-new", "-key", "rsa_leaf.key", "-subj", "/CN=rsa.olive.test", "-out", "rsa_leaf.csr"], d)
        run(["openssl", "x509", "-req", "-in", "rsa_leaf.csr", "-CA", "rsa_int.pem", "-CAkey", "rsa_int.key",
             "-CAcreateserial", "-out", "rsa_leaf.pem", "-days", "3650", "-sha256", "-extfile", "rsa_leaf.ext"], d)
        run(["openssl", "x509", "-in", "rsa_leaf.pem", "-outform", "DER", "-out", "rsa_leaf.der"], d)

        run(["openssl", "dgst", "-sha256", "-sign", "rsa_leaf.key",
             "-sigopt", "rsa_padding_mode:pss", "-sigopt", "rsa_pss_saltlen:digest",
             "-out", "rsa_cv_pss.sig", "cv_msg.bin"], d)
        run(["openssl", "dgst", "-sha256", "-sign", "rsa_leaf.key",
             "-out", "rsa_cv_pkcs1.sig", "cv_msg.bin"], d)

        # ---- 3. Ed25519 Root + Leaf (plus raw seeds for dynamic mock TLS server signing) ----
        run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", "ed_root.key"], d)
        run(["openssl", "req", "-x509", "-new", "-key", "ed_root.key",
             "-days", "3650", "-subj", "/CN=Olive Test Ed25519 Root CA", "-out", "ed_root.pem",
             "-addext", "basicConstraints=critical,CA:TRUE",
             "-addext", "keyUsage=critical,keyCertSign,cRLSign"], d)
        run(["openssl", "x509", "-in", "ed_root.pem", "-outform", "DER", "-out", "ed_root.der"], d)

        make_leaf_ext(d / "ed_leaf.ext", "DNS:ed.olive.test")
        run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", "ed_leaf.key"], d)
        run(["openssl", "pkey", "-in", "ed_leaf.key", "-outform", "DER", "-out", "ed_leaf_pk8.der"], d)
        run(["openssl", "req", "-new", "-key", "ed_leaf.key", "-subj", "/CN=ed.olive.test", "-out", "ed_leaf.csr"], d)
        run(["openssl", "x509", "-req", "-in", "ed_leaf.csr", "-CA", "ed_root.pem", "-CAkey", "ed_root.key",
             "-CAcreateserial", "-out", "ed_leaf.pem", "-days", "3650", "-extfile", "ed_leaf.ext"], d)
        run(["openssl", "x509", "-in", "ed_leaf.pem", "-outform", "DER", "-out", "ed_leaf.der"], d)
        run(["openssl", "pkeyutl", "-sign", "-inkey", "ed_leaf.key", "-rawin",
             "-in", "cv_msg.bin", "-out", "ed_cv.sig"], d)

        # ---- 4. Bad certs ----
        # Untrusted self-signed Ed25519 cert (valid host ed.olive.test, valid sig, NOT in trust store)
        run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", "bad_ss.key"], d)
        run(["openssl", "pkey", "-in", "bad_ss.key", "-outform", "DER", "-out", "bad_ss_pk8.der"], d)
        run(["openssl", "req", "-x509", "-new", "-key", "bad_ss.key", "-days", "3650",
             "-subj", "/CN=ed.olive.test", "-out", "bad_ss.pem",
             "-addext", "basicConstraints=CA:FALSE",
             "-addext", "keyUsage=critical,digitalSignature",
             "-addext", "extendedKeyUsage=serverAuth",
             "-addext", "subjectAltName=DNS:ed.olive.test"], d)
        run(["openssl", "x509", "-in", "bad_ss.pem", "-outform", "DER", "-out", "bad_ss.der"], d)

        # Non-CA intermediate (CA:FALSE) signing leaf
        (d / "nonca.ext").write_text("basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n", encoding="utf-8")
        run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", "nonca_int.key"], d)
        run(["openssl", "req", "-new", "-key", "nonca_int.key", "-subj", "/CN=Non CA Interm", "-out", "nonca_int.csr"], d)
        run(["openssl", "x509", "-req", "-in", "nonca_int.csr", "-CA", "ed_root.pem", "-CAkey", "ed_root.key",
             "-CAcreateserial", "-out", "nonca_int.pem", "-days", "3650", "-extfile", "nonca.ext"], d)
        run(["openssl", "x509", "-in", "nonca_int.pem", "-outform", "DER", "-out", "nonca_int.der"], d)
        run(["openssl", "x509", "-req", "-in", "ed_leaf.csr", "-CA", "nonca_int.pem", "-CAkey", "nonca_int.key",
             "-CAcreateserial", "-out", "nonca_leaf.pem", "-days", "3650", "-extfile", "ed_leaf.ext"], d)
        run(["openssl", "x509", "-in", "nonca_leaf.pem", "-outform", "DER", "-out", "nonca_leaf.der"], d)

        # PathLen violation: ed_root -> pl_int1 (pathlen:0) -> pl_int2 (CA:TRUE) -> pl_leaf
        run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", "pl_int1.key"], d)
        run(["openssl", "req", "-new", "-key", "pl_int1.key", "-subj", "/CN=PL Int 1", "-out", "pl_int1.csr"], d)
        run(["openssl", "x509", "-req", "-in", "pl_int1.csr", "-CA", "ed_root.pem", "-CAkey", "ed_root.key",
             "-CAcreateserial", "-out", "pl_int1.pem", "-days", "3650", "-extfile", "ca_p0.ext"], d)
        run(["openssl", "x509", "-in", "pl_int1.pem", "-outform", "DER", "-out", "pl_int1.der"], d)

        run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", "pl_int2.key"], d)
        run(["openssl", "req", "-new", "-key", "pl_int2.key", "-subj", "/CN=PL Int 2", "-out", "pl_int2.csr"], d)
        run(["openssl", "x509", "-req", "-in", "pl_int2.csr", "-CA", "pl_int1.pem", "-CAkey", "pl_int1.key",
             "-CAcreateserial", "-out", "pl_int2.pem", "-days", "3650", "-extfile", "ca.ext"], d)
        run(["openssl", "x509", "-in", "pl_int2.pem", "-outform", "DER", "-out", "pl_int2.der"], d)

        run(["openssl", "x509", "-req", "-in", "ed_leaf.csr", "-CA", "pl_int2.pem", "-CAkey", "pl_int2.key",
             "-CAcreateserial", "-out", "pl_leaf.pem", "-days", "3650", "-extfile", "ed_leaf.ext"], d)
        run(["openssl", "x509", "-in", "pl_leaf.pem", "-outform", "DER", "-out", "pl_leaf.der"], d)

        # Unknown critical extension
        make_leaf_ext(d / "crit.ext", "DNS:ed.olive.test", extra="1.2.3.4.5.6.7=critical,ASN1:UTF8String:boom\n")
        run(["openssl", "x509", "-req", "-in", "ed_leaf.csr", "-CA", "ed_root.pem", "-CAkey", "ed_root.key",
             "-CAcreateserial", "-out", "crit_leaf.pem", "-days", "3650", "-extfile", "crit.ext"], d)
        run(["openssl", "x509", "-in", "crit_leaf.pem", "-outform", "DER", "-out", "crit_leaf.der"], d)

        # Wrong EKU (emailProtection only)
        make_leaf_ext(d / "eku.ext", "DNS:ed.olive.test", eku="emailProtection")
        run(["openssl", "x509", "-req", "-in", "ed_leaf.csr", "-CA", "ed_root.pem", "-CAkey", "ed_root.key",
             "-CAcreateserial", "-out", "eku_leaf.pem", "-days", "3650", "-extfile", "eku.ext"], d)
        run(["openssl", "x509", "-in", "eku_leaf.pem", "-outform", "DER", "-out", "eku_leaf.der"], d)

        # Expired cert (use openssl x509 -days -1? Use openssl ca for exact dates or -not_before/-not_after!)
        # Check OpenSSL 3/4 support for -not_before/-not_after on req/x509 -req
        try:
            run(["openssl", "x509", "-req", "-in", "ed_leaf.csr", "-CA", "ed_root.pem", "-CAkey", "ed_root.key",
                 "-CAcreateserial", "-out", "expired.pem",
                 "-not_before", "20190101000000Z", "-not_after", "20200101000000Z",
                 "-extfile", "ed_leaf.ext"], d)
            run(["openssl", "x509", "-in", "expired.pem", "-outform", "DER", "-out", "expired.der"], d)
            run(["openssl", "x509", "-req", "-in", "ed_leaf.csr", "-CA", "ed_root.pem", "-CAkey", "ed_root.key",
                 "-CAcreateserial", "-out", "future.pem",
                 "-not_before", "20980101000000Z", "-not_after", "20990101000000Z",
                 "-extfile", "ed_leaf.ext"], d)
            run(["openssl", "x509", "-in", "future.pem", "-outform", "DER", "-out", "future.der"], d)
        except RuntimeError:
            # Fallback for older OpenSSL without -not_before/-not_after: generate via mini ca config
            (d / "index.txt").write_text("", encoding="utf-8")
            (d / "serial").write_text("10\n", encoding="utf-8")
            (d / "ca.cnf").write_text(
                "[ca]\ndefault_ca=myca\n[myca]\ndir=.\nnew_certs_dir=.\ndatabase=index.txt\nserial=serial\n"
                "certificate=ed_root.pem\nprivate_key=ed_root.key\ndefault_md=sha256\npolicy=pol\n"
                "[pol]\ncommonName=supplied\n", encoding="utf-8"
            )
            run(["openssl", "ca", "-batch", "-config", "ca.cnf", "-startdate", "20190101000000Z",
                 "-enddate", "20200101000000Z", "-extfile", "ed_leaf.ext", "-in", "ed_leaf.csr", "-out", "expired.pem"], d)
            run(["openssl", "x509", "-in", "expired.pem", "-outform", "DER", "-out", "expired.der"], d)
            run(["openssl", "ca", "-batch", "-config", "ca.cnf", "-startdate", "20980101000000Z",
                 "-enddate", "20990101000000Z", "-extfile", "ed_leaf.ext", "-in", "ed_leaf.csr", "-out", "future.pem"], d)
            run(["openssl", "x509", "-in", "future.pem", "-outform", "DER", "-out", "future.der"], d)

        ec_root_der = (d / "ec_root.der").read_bytes()
        rsa_root_der = (d / "rsa_root.der").read_bytes()
        ed_root_der = (d / "ed_root.der").read_bytes()
        ec_root_dn, ec_root_spki = extract_dn_spki(ec_root_der)
        rsa_root_dn, rsa_root_spki = extract_dn_spki(rsa_root_der)
        ed_root_dn, ed_root_spki = extract_dn_spki(ed_root_der)

        # Last 32 bytes of Ed25519 PKCS#8 DER are the raw 32-byte private seed
        ed_leaf_seed = (d / "ed_leaf_pk8.der").read_bytes()[-32:]
        bad_ss_seed = (d / "bad_ss_pk8.der").read_bytes()[-32:]

        parts = [
            "/* Auto-generated by tools/gen_tls_test_vectors.py using OpenSSL. */",
            "#pragma once",
            "#include <olive/types.h>",
            "",
            fmt("g_tv_cv_transcript", CV_TRANSCRIPT),
            fmt("g_tv_ec_root_dn", ec_root_dn),
            fmt("g_tv_ec_root_spki", ec_root_spki),
            fmt("g_tv_ec_leaf_der", (d / "ec_leaf.der").read_bytes()),
            fmt("g_tv_ec_cv_sig", (d / "ec_cv.sig").read_bytes()),
            fmt("g_tv_cn_san_der", (d / "cn_san.der").read_bytes()),
            fmt("g_tv_rsa_root_dn", rsa_root_dn),
            fmt("g_tv_rsa_root_spki", rsa_root_spki),
            fmt("g_tv_rsa_int_der", (d / "rsa_int.der").read_bytes()),
            fmt("g_tv_rsa_leaf_der", (d / "rsa_leaf.der").read_bytes()),
            fmt("g_tv_rsa_cv_pss_sig", (d / "rsa_cv_pss.sig").read_bytes()),
            fmt("g_tv_rsa_cv_pkcs1_sig", (d / "rsa_cv_pkcs1.sig").read_bytes()),
            fmt("g_tv_ed_root_dn", ed_root_dn),
            fmt("g_tv_ed_root_spki", ed_root_spki),
            fmt("g_tv_ed_leaf_der", (d / "ed_leaf.der").read_bytes()),
            fmt("g_tv_ed_leaf_seed", ed_leaf_seed),
            fmt("g_tv_ed_cv_sig", (d / "ed_cv.sig").read_bytes()),
            fmt("g_tv_bad_ss_der", (d / "bad_ss.der").read_bytes()),
            fmt("g_tv_bad_ss_seed", bad_ss_seed),
            fmt("g_tv_nonca_int_der", (d / "nonca_int.der").read_bytes()),
            fmt("g_tv_nonca_leaf_der", (d / "nonca_leaf.der").read_bytes()),
            fmt("g_tv_pl_int1_der", (d / "pl_int1.der").read_bytes()),
            fmt("g_tv_pl_int2_der", (d / "pl_int2.der").read_bytes()),
            fmt("g_tv_pl_leaf_der", (d / "pl_leaf.der").read_bytes()),
            fmt("g_tv_crit_leaf_der", (d / "crit_leaf.der").read_bytes()),
            fmt("g_tv_eku_leaf_der", (d / "eku_leaf.der").read_bytes()),
            fmt("g_tv_expired_der", (d / "expired.der").read_bytes()),
            fmt("g_tv_future_der", (d / "future.der").read_bytes()),
            "",
        ]
        OUT.write_text("\n".join(parts), encoding="utf-8")
        print(f"Wrote {OUT} ({OUT.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
