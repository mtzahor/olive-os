#!/usr/bin/env python3
"""Static, binary, and policy security auditor for Olive OS (with SARIF 2.1.0 output)."""

from __future__ import annotations

import argparse
import json
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

ELFS = [
    "build/kernel.elf",
    "build/init.elf",
    "build/shell.elf",
    "build/ramfs.elf",
    "build/desktop.elf",
    "build/apps.elf",
    "build/netd.elf",
]

ANALYZER_TARGETS = [
    ("kernel/proc/elf_load.c", ["-Iinclude", "-Ikernel"]),
    ("kernel/cap/cap.c", ["-Iinclude", "-Ikernel"]),
    ("kernel/storage/fat32.c", ["-Iinclude", "-Ikernel"]),
    ("kernel/input/hid_parse.c", ["-Iinclude", "-Ikernel"]),
    ("kernel/acpi/acpi.c", ["-Iinclude", "-Ikernel"]),
    ("kernel/acpi/pm.c", ["-Iinclude", "-Ikernel"]),
    ("kernel/console/bootlog.c", ["-Iinclude", "-Ikernel"]),
    ("user/netd/http.c", ["-Iinclude", "-Iuser", "-Iuser/netd"]),
    ("user/netd/x509.c", ["-Iinclude", "-Iuser", "-Iuser/netd"]),
    ("user/netd/ssh.c", ["-Iinclude", "-Iuser", "-Iuser/netd"]),
    ("user/lib/acpi_user.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/posix_sh.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/posix_cmds.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/posix_complete.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/man_pages.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/vi_editor.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/occ.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/occ_pp.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/occ_codegen.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/web_html.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/web_css.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/web_layout.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/web_sec.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/web_js.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/web_js_dom.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/lib/clipboard.c", ["-Iinclude", "-Iuser", "-Iuser/lib"]),
    ("user/ramfs.c", ["-Iinclude", "-Iuser"]),
]

PT_LOAD = 1
PT_GNU_STACK = 0x6474E551
PF_X = 0x1
PF_W = 0x2


def find_tool(candidates: list[str]) -> str | None:
    for c in candidates:
        if c.startswith("/") and Path(c).is_file():
            return c
        w = shutil.which(c)
        if w:
            return w
    return None


def check_elf_wx_nx(findings: list[dict]) -> int:
    checked = 0
    for rel in ELFS:
        p = ROOT / rel
        if not p.is_file():
            findings.append({
                "ruleId": "OLIVE-SEC-ELF-MISSING",
                "level": "warning",
                "message": f"ELF binary not built: {rel}",
                "file": rel,
                "line": 1,
            })
            continue
        data = p.read_bytes()
        if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
            findings.append({
                "ruleId": "OLIVE-SEC-ELF-INVALID",
                "level": "error",
                "message": f"Invalid ELF64 header: {rel}",
                "file": rel,
                "line": 1,
            })
            continue
        e_phoff = struct.unpack_from("<Q", data, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            if off + 56 > len(data):
                break
            p_type, p_flags = struct.unpack_from("<II", data, off)
            if p_type == PT_LOAD and (p_flags & (PF_W | PF_X)) == (PF_W | PF_X):
                findings.append({
                    "ruleId": "OLIVE-SEC-WX",
                    "level": "error",
                    "message": f"W+X PT_LOAD segment #{i} in {rel} (p_flags=0x{p_flags:x})",
                    "file": rel,
                    "line": 1,
                })
            if p_type == PT_GNU_STACK and (p_flags & PF_X):
                findings.append({
                    "ruleId": "OLIVE-SEC-EXEC-STACK",
                    "level": "error",
                    "message": f"Executable PT_GNU_STACK in {rel}",
                    "file": rel,
                    "line": 1,
                })
        checked += 1
    return checked


def check_ring0_no_fpu_sse(findings: list[dict]) -> bool:
    objdump = find_tool([
        "/opt/homebrew/opt/llvm/bin/llvm-objdump",
        "/usr/local/opt/llvm/bin/llvm-objdump",
        "llvm-objdump-20",
        "llvm-objdump-19",
        "llvm-objdump-18",
        "llvm-objdump",
        "objdump",
    ])
    kp = ROOT / "build/kernel.elf"
    if not objdump or not kp.is_file():
        return False
    r = subprocess.run([objdump, "-d", "-j", ".text", str(kp)], capture_output=True, text=True)
    if r.returncode != 0:
        return False
    bad_re = re.compile(r"\b(xmm|ymm|zmm)\d+\b|\bmovaps\b|\bmovups\b|\bfld\b|\bfst\b")
    hits = []
    for line in r.stdout.splitlines():
        if bad_re.search(line):
            hits.append(line.strip())
            if len(hits) >= 5:
                break
    for h in hits:
        findings.append({
            "ruleId": "OLIVE-SEC-RING0-FPU",
            "level": "error",
            "message": f"Forbidden FPU/SSE instruction in Ring 0 kernel.elf: {h}",
            "file": "build/kernel.elf",
            "line": 1,
        })
    return True


def check_storage_safety_guards(findings: list[dict]) -> None:
    """Verify kernel storage mutations require RIGHT_WRITE and enforce Linux/ESP guards."""
    blk_p = ROOT / "kernel/storage/blk.c"
    gpt_p = ROOT / "kernel/storage/gpt.c"
    sys_p = ROOT / "kernel/sys/syscalls.c"
    if not blk_p.is_file() or "blk_esp_path_allowed" not in blk_p.read_text(encoding="utf-8"):
        findings.append({
            "ruleId": "OLIVE-SEC-ESP-GUARD",
            "level": "error",
            "message": "Missing blk_esp_path_allowed ESP write guard in kernel/storage/blk.c",
            "file": "kernel/storage/blk.c",
            "line": 1,
        })
    if not gpt_p.is_file() or gpt_p.read_text(encoding="utf-8").count("kind != OLIVE_PART_OLIVE_DATA") < 2:
        findings.append({
            "ruleId": "OLIVE-SEC-GPT-GUARD",
            "level": "error",
            "message": "Missing OLIVE_PART_OLIVE_DATA hard protection in kernel/storage/gpt.c",
            "file": "kernel/storage/gpt.c",
            "line": 1,
        })
    if sys_p.is_file():
        st = sys_p.read_text(encoding="utf-8")
        if "is_mut ? RIGHT_WRITE : RIGHT_READ" not in st:
            findings.append({
                "ruleId": "OLIVE-SEC-STOR-RIGHTS",
                "level": "error",
                "message": "SYS_STORAGE_CTL must enforce RIGHT_WRITE for mutating ops",
                "file": "kernel/sys/syscalls.c",
                "line": 1,
            })
    if gpt_p.is_file():
        gt = gpt_p.read_text(encoding="utf-8")
        if "gpt_crc32(entries, ent_bytes) != le32(hdr + 88)" not in gt:
            findings.append({
                "ruleId": "OLIVE-SEC-GPT-ENTRY-CRC",
                "level": "error",
                "message": "GPT entry-array CRC32 must be verified before reading/modifying entries",
                "file": "kernel/storage/gpt.c",
                "line": 1,
            })
    for lock_rel in ("kernel/storage/fat32.c", "kernel/storage/gpt.c", "kernel/storage/blk.c"):
        lp = ROOT / lock_rel
        if lp.is_file() and "kmutex_lock(" not in lp.read_text(encoding="utf-8"):
            findings.append({
                "ruleId": "OLIVE-SEC-STOR-LOCKING",
                "level": "error",
                "message": f"Missing kmutex_lock synchronization in {lock_rel}",
                "file": lock_rel,
                "line": 1,
            })
    for gate_rel in ("user/gui/app_host.c", "user/shell.c"):
        gp = ROOT / gate_rel
        if gp.is_file():
            gtxt = gp.read_text(encoding="utf-8")
            if "OLIVE_DISPOSABLE_TEST_DISK.TAG" not in gtxt or "OLIVE_FEAT_HYPERVISOR" not in gtxt:
                findings.append({
                    "ruleId": "OLIVE-SEC-STORTEST-GATE",
                    "level": "error",
                    "message": f"stortest must be gated on QEMU + disposable sentinel in {gate_rel}",
                    "file": gate_rel,
                    "line": 1,
                })


def check_acpi_ec_guards(findings: list[dict]) -> None:
    """Verify EC registration/map/lock require RIGHT_EC_CONFIG and exclude PCI BARs & MCFG."""
    sys_p = ROOT / "kernel/sys/syscalls.c"
    acpi_p = ROOT / "kernel/acpi/acpi.c"
    if sys_p.is_file():
        st = sys_p.read_text(encoding="utf-8")
        for tok in ("OLIVE_ACPI_OP_EC_INDEX_REG", "OLIVE_ACPI_OP_EC_MEM_MAP", "OLIVE_ACPI_OP_EC_LOCK", "RIGHT_EC_CONFIG"):
            if tok not in st:
                findings.append({
                    "ruleId": "OLIVE-SEC-EC-RIGHTS",
                    "level": "error",
                    "message": f"kernel/sys/syscalls.c missing EC config gating token: {tok}",
                    "file": "kernel/sys/syscalls.c",
                    "line": 1,
                })
    if acpi_p.is_file():
        at = acpi_p.read_text(encoding="utf-8")
        for tok in ("pci_overlaps_mmio_bar", "pci_overlaps_io_bar", "g_acpi.mcfg", "ec_config_locked"):
            if tok not in at:
                findings.append({
                    "ruleId": "OLIVE-SEC-EC-BOUNDS",
                    "level": "error",
                    "message": f"kernel/acpi/acpi.c missing EC validation token: {tok}",
                    "file": "kernel/acpi/acpi.c",
                    "line": 1,
                })


def check_ramfs_mode_enforcement(findings: list[dict]) -> None:
    """Verify ramfs enforces owner_uid, sender_pid, and mode checks generically."""
    ramfs_p = ROOT / "user/ramfs.c"
    host_p = ROOT / "user/gui/app_host.c"
    if ramfs_p.is_file():
        rt = ramfs_p.read_text(encoding="utf-8")
        for token in ("sender_pid", "owner_uid", "can_read(", "can_write("):
            if token not in rt:
                findings.append({
                    "ruleId": "OLIVE-SEC-RAMFS-MODES",
                    "level": "error",
                    "message": f"user/ramfs.c missing required caller/mode enforcement token: {token}",
                    "file": "user/ramfs.c",
                    "line": 1,
                })
    if host_p.is_file():
        ht = host_p.read_text(encoding="utf-8")
        if "is_wifi_secret_path" in ht:
            findings.append({
                "ruleId": "OLIVE-SEC-RAMFS-PATH-HACK",
                "level": "error",
                "message": "user/gui/app_host.c must not rely on brittle is_wifi_secret_path() workaround",
                "file": "user/gui/app_host.c",
                "line": 1,
            })


def check_unsafe_c_apis(findings: list[dict]) -> None:
    bad_re = re.compile(r"\b(gets|strcpy|strcat|sprintf)\s*\(")
    for sub in ("boot", "kernel", "user"):
        for p in sorted((ROOT / sub).rglob("*.[ch]")):
            for lineno, line in enumerate(p.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
                if re.search(r"\b(a_strcpy|u_strcpy|n_strcpy_lim|strcpy_s)\s*\(", line):
                    continue
                if bad_re.search(line):
                    # Ignore function declarations/comments and embedded C stdlib header/runtime strings in occ
                    stripped = line.strip()
                    rel = str(p.relative_to(ROOT))
                    if stripped.startswith("/*") or stripped.startswith("*") or stripped.startswith("//"):
                        continue
                    if rel in ("user/lib/occ_pp.c", "user/lib/occ_codegen.c") and stripped.startswith('"'):
                        continue
                    findings.append({
                        "ruleId": "OLIVE-SEC-UNSAFE-API",
                        "level": "error",
                        "message": f"Unsafe C API call: {stripped}",
                        "file": rel,
                        "line": lineno,
                    })


def check_firmware_not_tracked(findings: list[dict]) -> None:
    r = subprocess.run(["git", "ls-files", "firmware/"], cwd=ROOT, capture_output=True, text=True)
    if r.returncode == 0 and r.stdout.strip():
        findings.append({
            "ruleId": "OLIVE-SEC-FW-TRACKED",
            "level": "error",
            "message": f"Proprietary firmware tracked in git: {r.stdout.strip()}",
            "file": "firmware/",
            "line": 1,
        })


def check_rolling_release_policy(findings: list[dict]) -> None:
    ver_re = re.compile(r"\bOlive\s+OS\s+v?\d+\.\d+|\bOLIVE_VERSION\b", re.IGNORECASE)
    for rel in ("README.md", "include/olive/bootinfo.h", "user/shell.c", "user/apps/app_terminal.c"):
        p = ROOT / rel
        if not p.is_file():
            continue
        for lineno, line in enumerate(p.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
            if ver_re.search(line):
                findings.append({
                    "ruleId": "OLIVE-POLICY-NO-VERSION",
                    "level": "error",
                    "message": f"Rolling-release policy violation (Olive OS version number): {line.strip()}",
                    "file": rel,
                    "line": lineno,
                })


def run_clang_analyzer(findings: list[dict]) -> int:
    cc = find_tool([
        "/opt/homebrew/opt/llvm/bin/clang",
        "/usr/local/opt/llvm/bin/clang",
        "clang-20",
        "clang-19",
        "clang-18",
        "clang",
    ])
    if not cc:
        return 0
    ran = 0
    for rel, incs in ANALYZER_TARGETS:
        p = ROOT / rel
        if not p.is_file():
            continue
        cmd = [
            cc,
            "--target=x86_64-unknown-none-elf",
            "-std=c11",
            "-ffreestanding",
            "-fno-builtin",
            "--analyze",
            "-Xanalyzer", "-analyzer-output=text",
            *incs,
            str(p),
        ]
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        ran += 1
        for line in (r.stdout + "\n" + r.stderr).splitlines():
            m = re.match(r"^([^:\s]+):(\d+):\d+:\s+(warning|error):\s+(.*)$", line)
            if m and "[clang-analyzer-" in m.group(4):
                findings.append({
                    "ruleId": "CLANG-STATIC-ANALYZER",
                    "level": "warning",
                    "message": m.group(4),
                    "file": rel,
                    "line": int(m.group(2)),
                })
    return ran


def write_sarif(findings: list[dict], out_path: Path) -> None:
    sarif = {
        "$schema": "https://json.schemastore.org/sarif-2.1.0.json",
        "version": "2.1.0",
        "runs": [
            {
                "tool": {
                    "driver": {
                        "name": "olive-security-audit",
                        "informationUri": "https://github.com/mtzahor/olive-os",
                        "rules": [],
                    }
                },
                "results": [
                    {
                        "ruleId": f["ruleId"],
                        "level": f["level"],
                        "message": {"text": f["message"]},
                        "locations": [
                            {
                                "physicalLocation": {
                                    "artifactLocation": {"uri": f["file"]},
                                    "region": {"startLine": max(1, int(f["line"]))},
                                }
                            }
                        ],
                    }
                    for f in findings
                ],
            }
        ],
    }
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(sarif, indent=2) + "\n", encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--sarif", default="", help="Write SARIF 2.1.0 report")
    ap.add_argument("--summary-md", default="", help="Write Markdown summary")
    ap.add_argument("--skip-analyzer", action="store_true")
    args = ap.parse_args()

    findings: list[dict] = []
    elfs_checked = check_elf_wx_nx(findings)
    fpu_checked = check_ring0_no_fpu_sse(findings)
    check_storage_safety_guards(findings)
    check_acpi_ec_guards(findings)
    check_ramfs_mode_enforcement(findings)
    check_unsafe_c_apis(findings)
    check_firmware_not_tracked(findings)
    check_rolling_release_policy(findings)
    analyzer_ran = 0 if args.skip_analyzer else run_clang_analyzer(findings)

    if args.sarif:
        write_sarif(findings, Path(args.sarif))

    errors = [f for f in findings if f["level"] == "error"]
    warnings = [f for f in findings if f["level"] == "warning"]

    print(
        f"[AUDIT] Checked {elfs_checked} ELF64 binaries (W^X/NX), "
        f"Ring0-no-FPU={'yes' if fpu_checked else 'skipped'}, "
        f"analyzer={analyzer_ran} files -> "
        f"{len(errors)} error(s), {len(warnings)} warning(s)"
    )
    for f in findings:
        print(f"  [{f['level'].upper()}] {f['ruleId']} {f['file']}:{f['line']} - {f['message']}")

    if args.summary_md:
        lines = [
            "### Olive OS Security Audit",
            "",
            f"- ELF64 W^X + NX-stack checked: `{elfs_checked}`",
            f"- Ring 0 zero-FPU/SSE check: `{'checked' if fpu_checked else 'skipped'}`",
            f"- Clang Static Analyzer files: `{analyzer_ran}`",
            f"- Errors: `{len(errors)}` | Warnings: `{len(warnings)}`",
        ]
        if findings:
            lines += ["", "| Level | Rule | Location | Message |", "|---|---|---|---|"]
            for f in findings:
                lines.append(f"| {f['level']} | `{f['ruleId']}` | `{f['file']}:{f['line']}` | {f['message']} |")
        Path(args.summary_md).write_text("\n".join(lines) + "\n", encoding="utf-8")

    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
