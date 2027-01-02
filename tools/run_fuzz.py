#!/usr/bin/env python3
"""Build and run Olive OS host LibFuzzer + ASan + UBSan harnesses."""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build" / "fuzz"
SEED_DIR = BUILD_DIR / "seeds"
SRC_DIR = BUILD_DIR / "src"
CRASH_DIR = BUILD_DIR / "crashes"

TARGETS = {
    "elf": {
        "harness": "tests/fuzz/fuzz_elf.c",
        "sources": ["kernel/proc/elf_load.c"],
        "includes": ["include", "tests/fuzz/mocks"],
    },
    "fat32": {
        "harness": "tests/fuzz/fuzz_fat32.c",
        "sources": ["kernel/storage/fat32.c"],
        "includes": ["include", "kernel/storage", "tests/fuzz/mocks"],
    },
    "hid": {
        "harness": "tests/fuzz/fuzz_hid.c",
        "sources": ["kernel/input/hid_parse.c"],
        "includes": ["include", "kernel/input", "tests/fuzz/mocks"],
    },
    "wifi_crypto": {
        "harness": "tests/fuzz/fuzz_wifi_crypto.c",
        "sources": ["kernel/net/wifi_crypto.c"],
        "includes": ["include", "kernel/net", "tests/fuzz/mocks"],
    },
    "net_crypto": {
        "harness": "tests/fuzz/fuzz_net_crypto.c",
        "sources": ["user/netd/crypto.c"],
        "includes": ["include", "user/netd", "tests/fuzz/mocks"],
    },
    "ssh": {
        "harness": "tests/fuzz/fuzz_ssh.c",
        "sources": ["user/netd/ssh.c", "user/netd/crypto.c"],
        "includes": ["include", "user/netd", "tests/fuzz/mocks"],
    },
    "http_tls": {
        "harness": "tests/fuzz/fuzz_http_tls.c",
        "sources": ["user/netd/http.c", "user/netd/tls13.c", "user/netd/x509.c", "user/netd/crypto.c"],
        "includes": ["include", "user/netd", "tests/fuzz/mocks"],
    },
    "wp_codec": {
        "harness": "tests/fuzz/fuzz_wp_codec.c",
        "sources": ["user/gui/wp_codec.c"],
        "includes": ["include", "tests/fuzz/mocks"],
    },
    "aml": {
        "harness": "tests/fuzz/fuzz_aml.c",
        "sources": ["user/lib/acpi_user.c"],
        "includes": ["include", "user/lib", "tests/fuzz/mocks"],
    },
    "posix_sh": {
        "harness": "tests/fuzz/fuzz_posix_sh.c",
        "sources": ["user/lib/posix_sh.c", "user/lib/posix_cmds.c", "user/lib/posix_complete.c", "user/lib/man_pages.c", "user/lib/vi_editor.c", "user/lib/occ.c", "user/lib/occ_pp.c", "user/lib/occ_codegen.c"],
        "includes": ["include", "user/lib", "tests/fuzz/mocks"],
    },
    "vi_man": {
        "harness": "tests/fuzz/fuzz_vi_man.c",
        "sources": ["user/lib/posix_sh.c", "user/lib/posix_cmds.c", "user/lib/posix_complete.c", "user/lib/man_pages.c", "user/lib/vi_editor.c", "user/lib/occ.c", "user/lib/occ_pp.c", "user/lib/occ_codegen.c"],
        "includes": ["include", "user/lib", "tests/fuzz/mocks"],
    },
    "occ": {
        "harness": "tests/fuzz/fuzz_occ.c",
        "sources": ["user/lib/occ.c", "user/lib/occ_pp.c", "user/lib/occ_codegen.c", "user/lib/posix_sh.c", "user/lib/posix_cmds.c", "user/lib/posix_complete.c", "user/lib/man_pages.c", "user/lib/vi_editor.c"],
        "includes": ["include", "user/lib", "tests/fuzz/mocks"],
    },
    "web": {
        "harness": "tests/fuzz/fuzz_web.c",
        "sources": [
            "user/lib/web_html.c",
            "user/lib/web_css.c",
            "user/lib/web_layout.c",
            "user/lib/web_sec.c",
            "user/lib/web_js.c",
            "user/lib/web_js_dom.c",
        ],
        "includes": ["include", "user/lib", "tests/fuzz/mocks"],
    },
    "clip": {
        "harness": "tests/fuzz/fuzz_clip.c",
        "sources": ["user/lib/clipboard.c"],
        "includes": ["include", "tests/fuzz/mocks"],
    },
}


def find_clang() -> str:
    env_cc = os.environ.get("FUZZ_CC")
    if env_cc and shutil.which(env_cc):
        return env_cc
    candidates = [
        "/opt/homebrew/opt/llvm/bin/clang",
        "/usr/local/opt/llvm/bin/clang",
        "clang-20",
        "clang-19",
        "clang-18",
        "clang",
    ]
    for c in candidates:
        if os.path.isabs(c) and os.path.isfile(c):
            return c
        w = shutil.which(c)
        if w:
            return w
    raise RuntimeError("No Clang compiler with libFuzzer found")


def stage_source(rel_path: str) -> Path:
    """Copy a C source into build/fuzz/src redirecting ../olive.h to host mock olive.h."""
    src = ROOT / rel_path
    dst = SRC_DIR / rel_path.replace("/", "__")
    text = src.read_text(encoding="utf-8")
    patched = text.replace('#include "../olive.h"', '#include "olive.h"')
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_text(f'#line 1 "{src}"\n{patched}', encoding="utf-8")
    return dst


def make_seed_elf() -> bytes:
    buf = bytearray(128)
    buf[0:4] = b"\x7fELF"
    buf[4] = 2  # ELFCLASS64
    buf[5] = 1  # ELFDATA2LSB
    buf[6] = 1
    struct.pack_into("<HHIQQQIHHHHHH", buf, 16, 2, 62, 1, 0x400000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    struct.pack_into("<IIQQQQQQ", buf, 64, 1, 5, 120, 0x400000, 0x400000, 8, 4096, 4096)
    return bytes(buf)


def make_seed_fat32() -> bytes:
    # Minimal 64 KiB FAT32 volume image in memory
    bps = 512
    spc = 1
    rsvd = 2
    nfats = 1
    fatsz = 1
    total_secs = 64
    buf = bytearray(total_secs * bps)
    buf[0:3] = b"\xEB\x58\x90"
    buf[3:11] = b"OLIVEFAT"
    struct.pack_into("<HBHBHHBHHHII", buf, 11, bps, spc, rsvd, nfats, 0, 0, 0xF8, 0, 32, 2, 0, total_secs)
    struct.pack_into("<IHHIIHH", buf, 36, fatsz, 0, 0, 2, 1, 0, 0)
    buf[66] = 0x29
    buf[71:82] = b"OLIVE      "
    buf[82:90] = b"FAT32   "
    buf[510:512] = b"\x55\xAA"
    # FAT table: EOC for cluster 2
    fat_off = rsvd * bps
    struct.pack_into("<III", buf, fat_off, 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF)
    # Root dir entry: README.TXT
    data_off = (rsvd + nfats * fatsz) * bps
    buf[data_off:data_off + 11] = b"README  TXT"
    buf[data_off + 11] = 0x20
    struct.pack_into("<HI", buf, data_off + 26, 3, 5)
    struct.pack_into("<I", buf, fat_off + 12, 0x0FFFFFFF)
    buf[data_off + bps:data_off + bps + 5] = b"hello"
    return bytes(buf)


def make_seed_hid() -> bytes:
    # Standard mouse HID descriptor prefixed by half-length byte
    mouse = bytes([
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
        0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
        0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0, 0xC0,
    ])
    return bytes([len(mouse) // 2]) + mouse + b"\x01\x05\xfb\x00"


def make_seed_wp() -> bytes:
    # Valid tiny 16x16 OLVW header + 1 entry (OliveWpEntry = 226 bytes)
    hdr = struct.pack("<IIII", 0x57564C4F, 1, 0, 0)
    ent = bytearray(226)
    ent[0:5] = b"olive"
    data_off = len(hdr) + len(ent)
    # width=16, height=16, thumb_w=0, thumb_h=0, thumb_off, data_off, data_size=16, accent_hint
    struct.pack_into("<HHHHIIII", ent, 74, 16, 16, 0, 0, data_off, data_off, 16, 0x0088AA66)
    for i in range(64):
        ent[98 + i] = 8
        ent[162 + i] = 8
    return hdr + bytes(ent) + b"\x00" * 16


def make_seed_aml() -> bytes:
    # Realistic AML snippet:
    # Device(BAT0) { Name(_HID, EisaId("PNP0C0A")) }
    # Name(_S5_, Package() { 5, 0 })
    # ThermalZone(TZ00) {}
    bat_body = b"BAT0" + b"\x08_HID" + b"\x0C\x41\xD0\x0C\x0A"
    bat = b"\x5B\x82" + bytes([1 + len(bat_body)]) + bat_body
    s5 = b"\x08_S5_\x12\x06\x02\x0A\x05\x00"
    tz = b"\x5B\x85\x05TZ00"
    return bat + s5 + tz


def ensure_seeds(name: str) -> Path:
    sdir = SEED_DIR / name
    sdir.mkdir(parents=True, exist_ok=True)
    if name == "elf":
        (sdir / "valid.elf").write_bytes(make_seed_elf())
    elif name == "fat32":
        (sdir / "mini.fat32").write_bytes(make_seed_fat32())
    elif name == "hid":
        (sdir / "mouse.hid").write_bytes(make_seed_hid())
    elif name == "wifi_crypto":
        (sdir / "sample.bin").write_bytes(bytes(range(96)))
    elif name == "net_crypto":
        (sdir / "sample.bin").write_bytes(bytes(range(128)))
    elif name == "http_tls":
        (sdir / "chunked.http").write_bytes(
            b"https://example.com:443/index.html\r\nContent-Length: 5\r\n\r\n5\r\nhello\r\n0\r\n\r\n"
        )
        (sdir / "cert.der").write_bytes(b"\x30\x20\x06\x03\x55\x04\x03\x0c\x0bexample.com\x00")
    elif name == "wp_codec":
        (sdir / "tiny.olvw").write_bytes(make_seed_wp())
    elif name == "aml":
        (sdir / "dsdt_sample.aml").write_bytes(make_seed_aml())
    elif name == "posix_sh":
        (sdir / "pipeline.sh").write_bytes(
            b"echo hello | tr a-z A-Z | rev\n"
            b"x=6; y=7; echo $((x * y + (1 << 3)))\n"
            b"printf 'c\\na\\nb\\na\\n' > /tmp/t && sort -u /tmp/t | wc -l\n"
            b"for i in 1 2 3; do echo item-$i; done | grep -c item\n"
            b"if [ -f a.txt ]; then sed 's/alpha/OMEGA/g' a.txt; fi\n"
            b"case foo in f*) echo matched ;; esac\n"
            b"echo -n olive | base64 | base64 -d\n"
            b"seq 1 5 | awk '{s+=$1} END {print s}'\n"
            b"man vi | head -n 5\n"
            b"vi -c 'a hello' -c '1s/hello/world/' -c 'wq' /tmp/f\n"
        )
        (sdir / "for_glob.sh").write_bytes(
            b"for n in $(seq 1 40); do echo x > /tmp/f$n; done\n"
            b"for f in a b /tmp/*; do echo $f; done | wc -l\n"
            b"printf '99999999999999999999\\n1\\n' | sort -n | head -n 1\n"
            b"echo abc | cut -c 99999999999-99999999999\n"
            b"echo abc | sed 99999999999999999999p\n"
            b"echo 1 2 | awk '{print $99999999999}'\n"
        )
    elif name == "vi_man":
        (sdir / "roff.1").write_bytes(
            b"\x01.TH DEMO 1\n.SH NAME\ndemo \\- sample\n.SH DESCRIPTION\n"
            b".TP\n.B -v\nVerbose output.\n"
        )
        (sdir / "keys.bin").write_bytes(
            b"\x00ihello world\x080dw:%s/world/olive/g\n:u\n"
        )
    elif name == "occ":
        (sdir / "fib.c").write_bytes(
            b"#define N 10\n"
            b"int fib(int n){if(n<=1)return n;return fib(n-1)+fib(n-2);}\n"
            b"int g = 42;\n"
            b"int main(void){\n"
            b"  int a[4]; int *p = a;\n"
            b"  for(int i=0;i<4;i++) p[i] = i * 2;\n"
            b"  printf(\"fib=%d g=%d\\n\", fib(N), g + a[3]);\n"
            b"  return 0;\n"
            b"}\n"
        )
    elif name == "web":
        (sdir / "sample.html").write_bytes(
            b"\x07<html><body><div id='x'>hi</div><script>"
            b"let a=[1,2,3];document.getElementById('x').textContent=String(a.length);"
            b"</script></body></html>"
        )
    elif name == "clip":
        (sdir / "set.bin").write_bytes(b"\x00\x05text/plain")
        (sdir / "list.bin").write_bytes(b"\x02\x10")
    return sdir


def run_target(cc: str, name: str, duration: int, corpus_dir: Path | None) -> dict:
    spec = TARGETS[name]
    sdir = ensure_seeds(name)
    cdir = corpus_dir / name if corpus_dir else sdir
    cdir.mkdir(parents=True, exist_ok=True)
    if cdir != sdir and not any(cdir.iterdir()):
        for f in sdir.iterdir():
            shutil.copy2(f, cdir / f.name)

    art_dir = CRASH_DIR / name
    art_dir.mkdir(parents=True, exist_ok=True)

    staged = [str(stage_source(s)) for s in spec["sources"]]
    bin_path = BUILD_DIR / f"fuzz_{name}"
    cmd = [
        cc,
        "-std=c11",
        "-O1",
        "-g",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fsanitize=fuzzer,address,undefined",
        "-fno-sanitize-recover=all",
    ]
    for inc in spec["includes"]:
        cmd += ["-I", str(ROOT / inc)]
    cmd += [str(ROOT / spec["harness"]), *staged, "-o", str(bin_path)]

    t0 = time.monotonic()
    b = subprocess.run(cmd, capture_output=True, text=True)
    if b.returncode != 0:
        return {
            "name": name,
            "ok": False,
            "phase": "build",
            "elapsed": time.monotonic() - t0,
            "log": (b.stdout + "\n" + b.stderr)[-4000:],
        }

    run_cmd = [
        str(bin_path),
        str(cdir),
        f"-max_total_time={duration}",
        "-max_len=65536",
        "-rss_limit_mb=1024",
        f"-artifact_prefix={art_dir}/",
        "-print_final_stats=1",
    ]
    env = os.environ.copy()
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1:abort_on_error=1"
    r = subprocess.run(run_cmd, capture_output=True, text=True, env=env)
    out = (r.stdout + "\n" + r.stderr)
    return {
        "name": name,
        "ok": r.returncode == 0,
        "phase": "run",
        "elapsed": time.monotonic() - t0,
        "log": out[-4000:],
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", default="all", help="Target name or 'all'")
    ap.add_argument("--duration", type=int, default=15, help="Seconds per target")
    ap.add_argument("--corpus-dir", default="", help="Optional persistent corpus root")
    ap.add_argument("--summary-md", default="", help="Optional markdown summary output")
    args = ap.parse_args()

    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    cc = find_clang()
    print(f"[FUZZ] Using compiler: {cc}")

    names = list(TARGETS.keys()) if args.target == "all" else [args.target]
    for n in names:
        if n not in TARGETS:
            print(f"[FUZZ] Unknown target: {n}", file=sys.stderr)
            return 2

    croot = Path(args.corpus_dir) if args.corpus_dir else None
    results = []
    any_fail = False
    for n in names:
        print(f"[FUZZ] === {n} ({args.duration}s) ===")
        res = run_target(cc, n, args.duration, croot)
        results.append(res)
        status = "PASS" if res["ok"] else f"FAIL ({res['phase']})"
        print(f"[FUZZ] {n}: {status} in {res['elapsed']:.1f}s")
        if not res["ok"]:
            any_fail = True
            print(res["log"])

    if args.summary_md:
        lines = [
            "### Olive OS LibFuzzer Summary",
            "",
            "| Target | Status | Elapsed |",
            "|---|---|---|",
        ]
        for r in results:
            st = "PASS" if r["ok"] else f"FAIL ({r['phase']})"
            lines.append(f"| `{r['name']}` | {st} | {r['elapsed']:.1f}s |")
        Path(args.summary_md).write_text("\n".join(lines) + "\n", encoding="utf-8")

    return 1 if any_fail else 0


if __name__ == "__main__":
    raise SystemExit(main())
