#!/usr/bin/env python3
"""Live QEMU fault-injection and adversarial security harness for Olive OS."""

from __future__ import annotations

import argparse
import os
import select
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build"


def make_corrupt_gpt_image(path: Path) -> None:
    """Create a 2 MiB raw image with a protective MBR and corrupted GPT header/entries."""
    size = 2 * 1024 * 1024
    buf = bytearray(size)
    # Protective MBR entry type 0xEE
    buf[446 + 4] = 0xEE
    struct.pack_into("<II", buf, 446 + 8, 1, (size // 512) - 1)
    buf[510:512] = b"\x55\xAA"
    # Deliberately malformed GPT header: huge num_entries, bad CRC, overflowing LBA
    buf[512:520] = b"EFI PART"
    struct.pack_into("<IIII", buf, 520, 0x00010000, 92, 0xDEADBEEF, 0)
    struct.pack_into("<QQQQ", buf, 536, 1, 0xFFFFFFFFFFFFFFF0, 2, 0xFFFFFFFFFFFFFFF0)
    struct.pack_into("<QIII", buf, 584, 0xFFFFFFFFFFFF0000, 0xFFFF0000, 512, 0xBAD0BEEF)
    path.write_bytes(buf)


def make_cyclic_fat32_image(path: Path) -> None:
    """Create a 2 MiB FAT32 image with a self-looping root dir cluster and cyclic file chain."""
    bps = 512
    spc = 1
    rsvd = 32
    nfats = 2
    fatsz = 32
    total_secs = 4096
    buf = bytearray(total_secs * bps)
    buf[0:3] = b"\xEB\x58\x90"
    buf[3:11] = b"OLIVEFLT"
    struct.pack_into("<HBHBHHBHHHII", buf, 11, bps, spc, rsvd, nfats, 0, 0, 0xF8, 0, 32, 2, 0, total_secs)
    struct.pack_into("<IHHIIHH", buf, 36, fatsz, 0, 0, 2, 1, 6, 0)
    buf[66] = 0x29
    buf[71:82] = b"FAULTFAT   "
    buf[82:90] = b"FAT32   "
    buf[510:512] = b"\x55\xAA"

    # FAT1 and FAT2: cluster 2 -> 2 (cycle in root dir!), cluster 3 -> 4 -> 3 (cycle in file!)
    for fi in range(nfats):
        foff = (rsvd + fi * fatsz) * bps
        struct.pack_into("<IIIII", buf, foff, 0x0FFFFFF8, 0x0FFFFFFF, 2, 4, 3)

    data_off = (rsvd + nfats * fatsz) * bps
    # Root directory entry pointing to cyclic file LOOP.TXT (cluster 3, claimed size 65536)
    buf[data_off:data_off + 11] = b"LOOP    TXT"
    buf[data_off + 11] = 0x20
    struct.pack_into("<HI", buf, data_off + 26, 3, 65536)
    path.write_bytes(buf)


def qemu_ufs_has_fault_inject() -> bool:
    """Return True if this QEMU build supports UFS x-fault-inject-mode."""
    try:
        r = subprocess.run(
            ["qemu-system-x86_64", "-device", "ufs,help"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        return "x-fault-inject-mode" in (r.stdout + "\n" + r.stderr)
    except Exception:
        return False


def make_corrupt_ufs_image(path: Path) -> None:
    """Create a 2 MiB raw image with corrupt GPT header and garbage payload for UFS fallback."""
    make_corrupt_gpt_image(path)
    with path.open("r+b") as f:
        f.seek(4096)
        f.write(b"\xA5\x5A\xDE\xAD" * 1024)


def _format_rc(rc: int) -> str:
    if rc < 0:
        try:
            return f"{rc} ({signal.Signals(-rc).name})"
        except ValueError:
            pass
    return str(rc)


def run_qemu_scenario(
    name: str,
    cmd: list[str],
    commands: list[str],
    required_markers: list[str],
    timeout: float,
) -> dict:
    print(f"\n[FAULT] === Scenario: {name} ===")
    dbg_fd, dbg_path = tempfile.mkstemp(prefix="olive_fault_dbg_", suffix=".log")
    os.close(dbg_fd)
    full_cmd = [*cmd, "-d", "cpu_reset,guest_errors", "-D", dbg_path]
    proc = subprocess.Popen(
        full_cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=0,
    )
    chunks: list[str] = []
    full = ""
    start = time.monotonic()
    sent_cmds = False
    shutdown_sent_at: float | None = None
    cmd_idx = 0
    last_send = 0.0
    exited_cleanly = False
    unexpected_rc: int | None = None
    unexpected_at: float | None = None
    dbg_tail = ""

    try:
        assert proc.stdout is not None and proc.stdin is not None
        fd = proc.stdout.fileno()
        while time.monotonic() - start < timeout:
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                raw = os.read(fd, 4096)
                if not raw:
                    if shutdown_sent_at is None and unexpected_rc is None:
                        try:
                            unexpected_rc = proc.wait(timeout=2.0)
                            unexpected_at = time.monotonic() - start
                        except subprocess.TimeoutExpired:
                            pass
                    break
                text = raw.decode("utf-8", errors="replace")
                chunks.append(text)
                full = "".join(chunks)
                sys.stdout.write(text)
                sys.stdout.flush()
                if "[PANIC]" in full or "[INIT] FAIL:" in full:
                    break

            if proc.poll() is not None:
                if shutdown_sent_at is None and unexpected_rc is None:
                    unexpected_rc = proc.returncode
                    unexpected_at = time.monotonic() - start
                break

            if not sent_cmds and "[DESKTOP] Olive GUI online" in full:
                sent_cmds = True
                last_send = time.monotonic()

            if sent_cmds and cmd_idx < len(commands) and (time.monotonic() - last_send) > 0.65:
                c = commands[cmd_idx]
                proc.stdin.write((c + "\n").encode("ascii"))
                proc.stdin.flush()
                if c == "shutdown":
                    shutdown_sent_at = time.monotonic()
                cmd_idx += 1
                last_send = time.monotonic()

            if shutdown_sent_at is not None and (time.monotonic() - shutdown_sent_at) > 6.0:
                break

        if shutdown_sent_at is not None:
            try:
                rc = proc.wait(timeout=5.0)
                exited_cleanly = (rc == 0)
            except subprocess.TimeoutExpired:
                exited_cleanly = False
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        try:
            dbg_text = Path(dbg_path).read_text(encoding="utf-8", errors="replace")
            dbg_tail = "\n".join(dbg_text.splitlines()[-60:])
        except OSError:
            dbg_tail = ""
        try:
            os.unlink(dbg_path)
        except OSError:
            pass

    elapsed = time.monotonic() - start
    missing = [m for m in required_markers if m not in full]
    panic = "[PANIC]" in full or "[INIT] FAIL:" in full
    ok = (not panic) and (not missing) and exited_cleanly
    reason = ""
    if panic:
        reason = "kernel panic or init failure"
    elif unexpected_rc is not None:
        reason = f"QEMU exited unexpectedly rc={_format_rc(unexpected_rc)} at {unexpected_at:.2f}s"
    elif missing:
        reason = f"missing markers: {missing}"
    elif not exited_cleanly:
        reason = "did not exit cleanly (rc != 0 or timeout)"

    if not ok:
        if unexpected_rc is not None and unexpected_at is not None:
            print(f"[FAULT] {name}: QEMU exited unexpectedly with returncode={_format_rc(unexpected_rc)} at {unexpected_at:.2f}s", file=sys.stderr)
        if dbg_tail:
            print(f"--- QEMU debug log (cpu_reset,guest_errors) tail for {name} ---", file=sys.stderr)
            print(dbg_tail, file=sys.stderr)

    print(f"[FAULT] {name}: {'PASS' if ok else 'FAIL'} in {elapsed:.1f}s {reason}")
    return {"name": name, "ok": ok, "elapsed": elapsed, "reason": reason}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ovmf", required=True)
    ap.add_argument("--image", required=True)
    ap.add_argument("--quick", action="store_true", help="Run only security_and_crash_storm")
    ap.add_argument("--summary-md", default="")
    args = ap.parse_args()

    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    results: list[dict] = []

    base_efi = [
        "-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf}",
        "-drive", f"format=raw,file={args.image},snapshot=on,file.locking=off",
        "-display", "none",
        "-serial", "stdio",
        "-no-reboot",
    ]

    # Scenario 1: Adversarial Ring 3 security checks + 12-fault hardware exception storm
    s1_cmd = [
        "qemu-system-x86_64",
        "-machine", "q35",
        "-accel", "tcg,thread=single",
        "-cpu", "qemu64,+apic",
        "-smp", "4", "-m", "512M",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-kbd,bus=xhci.0",
        "-device", "usb-mouse,bus=xhci.0",
        "-audiodev", "none,id=snd0",
        "-device", "ich9-intel-hda,id=hda0",
        "-device", "hda-duplex,bus=hda0.0,audiodev=snd0",
        "-drive", f"id=ufs0,if=none,format=raw,readonly=on,file.locking=off,file={args.image}",
        "-device", "ufs,id=ufsc0",
        "-device", "ufs-lu,bus=ufsc0,drive=ufs0,lun=0",
        "-netdev", "user,id=net0",
        "-device", "e1000e,netdev=net0",
        *base_efi,
    ]
    results.append(run_qemu_scenario(
        "security_and_crash_storm",
        s1_cmd,
        ["sectest", "faultstorm", "shutdown"],
        [
            "[DESKTOP] Olive GUI online",
            "[SECTEST] PASS: All Ring 3 kernel boundary, capability, and ELF W^X checks passed",
            "[FAULTSTORM] PASS: 12 isolated Ring 3 hardware faults survived",
            "Shutting down...",
        ],
        timeout=90.0,
    ))

    if not args.quick:
        # Scenario 2: Corrupt GPT + Cyclic FAT32 + QEMU native UFS timeout injection (or corrupt UFS fallback)
        corrupt_gpt = BUILD_DIR / "fault-corrupt-gpt.img"
        cyclic_fat = BUILD_DIR / "fault-cyclic-fat32.img"
        make_corrupt_gpt_image(corrupt_gpt)
        make_cyclic_fat32_image(cyclic_fat)

        if qemu_ufs_has_fault_inject():
            ufs_file = args.image
            ufs_dev = "ufs,id=ufsc0,x-fault-inject-mode=timeout,x-fault-inject-tag=1"
            print("[FAULT] QEMU supports UFS x-fault-inject-mode=timeout")
        else:
            corrupt_ufs = BUILD_DIR / "fault-corrupt-ufs.img"
            make_corrupt_ufs_image(corrupt_ufs)
            ufs_file = str(corrupt_ufs)
            ufs_dev = "ufs,id=ufsc0"
            print("[FAULT] QEMU lacks x-fault-inject-mode; using corrupt UFS image fallback")

        s2_cmd = [
            "qemu-system-x86_64",
            "-machine", "q35",
        "-accel", "tcg,thread=single",
        "-cpu", "qemu64,+apic",
            "-smp", "2", "-m", "384M",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
            "-device", "usb-mouse,bus=xhci.0",
            "-drive", f"id=ufs0,if=none,format=raw,readonly=on,file.locking=off,file={ufs_file}",
            "-device", ufs_dev,
            "-device", "ufs-lu,bus=ufsc0,drive=ufs0,lun=0",
            "-drive", f"id=nvme0,if=none,format=raw,readonly=on,file.locking=off,file={corrupt_gpt}",
            "-device", "nvme,drive=nvme0,serial=CORRUPTGPT1",
            "-drive", f"id=usb0,if=none,format=raw,readonly=on,file.locking=off,file={cyclic_fat}",
            "-device", "usb-storage,bus=xhci.0,drive=usb0",
            *base_efi,
        ]
        results.append(run_qemu_scenario(
            "corrupt_storage_and_ufs_timeout",
            s2_cmd,
            ["lsblk", "diskls 0 /", "diskls 1 /", "diskcat 0 /LOOP.TXT", "sectest", "shutdown"],
            [
                "[DESKTOP] Olive GUI online",
                "[SECTEST] PASS: All Ring 3 kernel boundary, capability, and ELF W^X checks passed",
                "Shutting down...",
            ],
            timeout=90.0,
        ))

        # Scenario 3: Degraded minimal hardware (1 vCPU, 192 MiB RAM, no audio/storage/NIC)
        s3_cmd = [
            "qemu-system-x86_64",
            "-machine", "q35",
        "-accel", "tcg,thread=single",
        "-cpu", "qemu64,+apic",
            "-smp", "1", "-m", "192M",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
            "-device", "usb-mouse,bus=xhci.0",
            *base_efi,
        ]
        results.append(run_qemu_scenario(
            "degraded_minimal_hw",
            s3_cmd,
            ["cpus", "audio", "lsblk", "net", "gpubench", "sectest", "shutdown"],
            [
                "[DESKTOP] Olive GUI online",
                "[SECTEST] PASS: All Ring 3 kernel boundary, capability, and ELF W^X checks passed",
                "Shutting down...",
            ],
            timeout=75.0,
        ))

    if args.summary_md:
        lines = [
            "### Olive OS QEMU Fault-Injection Summary",
            "",
            "| Scenario | Status | Elapsed | Notes |",
            "|---|---|---|---|",
        ]
        for r in results:
            st = "PASS" if r["ok"] else "FAIL"
            lines.append(f"| `{r['name']}` | {st} | {r['elapsed']:.1f}s | {r['reason'] or 'ok'} |")
        Path(args.summary_md).write_text("\n".join(lines) + "\n", encoding="utf-8")

    return 0 if all(r["ok"] for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
