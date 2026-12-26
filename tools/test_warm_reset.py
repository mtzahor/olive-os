#!/usr/bin/env python3
"""Headless QEMU+OVMF test proving RAM markers survive a warm reset across UEFI reboot."""

from __future__ import annotations

import argparse
import os
import re
import select
import signal
import subprocess
import sys
import time


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ovmf", required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--timeout", type=float, default=90.0)
    args = parser.parse_args()

    # Deliberately omit -no-reboot so warm reset re-enters OVMF with guest RAM intact.
    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35,accel=tcg",
        "-cpu", "qemu64,+apic,+x2apic",
        "-smp", "4",
        "-m", "512M",
        "-audiodev", "none,id=snd0",
        "-device", "ich9-intel-hda,id=hda0",
        "-device", "hda-duplex,bus=hda0.0,audiodev=snd0",
        "-netdev", "user,id=net0",
        "-device", "e1000e,netdev=net0",
        "-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf}",
        "-drive", f"format=raw,file={args.image},snapshot=on,file.locking=off",
        "-display", "none",
        "-serial", "stdio",
    ]

    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=0,
    )

    chunks: list[str] = []
    full = ""
    start = time.monotonic()
    stage = 0  # 0=boot1 wait desktop, 1=wait boot2 banner, 2=wait boot2 desktop, 3=wait ramprobe, 4=wait shutdown
    ramprobe_sent_at = 0.0
    shutdown_sent_at = 0.0
    exited_cleanly = False

    def send_line(s: str) -> None:
        assert proc.stdin is not None
        proc.stdin.write((s + "\n").encode("ascii"))
        proc.stdin.flush()

    try:
        assert proc.stdout is not None and proc.stdin is not None
        fd = proc.stdout.fileno()
        while time.monotonic() - start < args.timeout:
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                raw = os.read(fd, 4096)
                if not raw:
                    break
                text = raw.decode("utf-8", errors="replace")
                chunks.append(text)
                full = "".join(chunks)
                sys.stdout.write(text)
                sys.stdout.flush()
                if "[PANIC]" in full or "[INIT] FAIL:" in full:
                    break

            if proc.poll() is not None:
                break

            boot_count = full.count("Olive Microkernel UEFI Bootloader")
            desktop_count = full.count("[DESKTOP] Olive GUI online")

            if stage == 0 and desktop_count >= 1:
                send_line("reboot")
                stage = 1
            elif stage == 1 and boot_count >= 2:
                stage = 2
            elif stage == 2 and desktop_count >= 2:
                send_line("ramprobe")
                ramprobe_sent_at = time.monotonic()
                stage = 3
            elif stage == 3 and (time.monotonic() - ramprobe_sent_at) > 0.8:
                send_line("shutdown")
                shutdown_sent_at = time.monotonic()
                stage = 4
            elif stage == 4 and (time.monotonic() - shutdown_sent_at) > 7.0:
                break

        if stage == 4:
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

    if "[PANIC]" in full or "[INIT] FAIL:" in full:
        print("\n[WARM-RESET TEST FAILED] Kernel panic or init failure detected", file=sys.stderr)
        return 1

    parts = full.split("Olive Microkernel UEFI Bootloader")
    if len(parts) < 3:
        print(f"\n[WARM-RESET TEST FAILED] Expected 2 boots, saw {len(parts) - 1}", file=sys.stderr)
        return 1

    boot1 = parts[1]
    boot2 = parts[2]
    errors: list[str] = []

    if "[OLIVE BOOT] RAM probe: COLD/ABSENT" not in boot1:
        errors.append("boot1 missing '[OLIVE BOOT] RAM probe: COLD/ABSENT'")
    m1 = re.search(r"\[RAMPROBE\] Armed (\d+) slot\(s\) in RAM \(boot_id=(0x[0-9a-f]+), seq=(\d+)\)", boot1)
    if not m1:
        errors.append("boot1 missing '[RAMPROBE] Armed ...'")
        boot_id_1 = ""
        seq_1 = ""
    else:
        armed1, boot_id_1, seq_1 = m1.group(1), m1.group(2), m1.group(3)
        if int(armed1) < 1:
            errors.append(f"boot1 armed {armed1} slots (expected >= 1)")
        if seq_1 != "1":
            errors.append(f"boot1 seq={seq_1} (expected 1)")

    if "[OLIVE BOOT] RAM probe: SURVIVED (3/3 slots)" not in boot2:
        errors.append("boot2 missing '[OLIVE BOOT] RAM probe: SURVIVED (3/3 slots)'")

    m2 = re.search(
        r"\[RAMPROBE\] PASS: RAM marker SURVIVED warm reset \((\d+)/(\d+) slots, prev_boot_id=(0x[0-9a-f]+), prev_seq=(\d+) -> seq=(\d+)\)",
        boot2,
    )
    if not m2:
        errors.append("boot2 missing '[RAMPROBE] PASS: RAM marker SURVIVED warm reset ...'")
    else:
        surv, elig, prev_id, prev_seq, cur_seq = m2.groups()
        if surv != "3" or elig != "3":
            errors.append(f"boot2 survived {surv}/{elig} slots (expected 3/3)")
        if boot_id_1 and prev_id != boot_id_1:
            errors.append(f"boot2 prev_boot_id={prev_id} != boot1 boot_id={boot_id_1}")
        if prev_seq != "1" or cur_seq != "2":
            errors.append(f"boot2 seq transition prev_seq={prev_seq} -> seq={cur_seq} (expected 1 -> 2)")

    m2a = re.search(r"\[RAMPROBE\] Armed (\d+) slot\(s\) in RAM \(boot_id=(0x[0-9a-f]+), seq=(\d+)\)", boot2)
    if not m2a:
        errors.append("boot2 missing '[RAMPROBE] Armed ...'")
    else:
        boot_id_2 = m2a.group(2)
        if boot_id_1 and boot_id_2 == boot_id_1:
            errors.append(f"boot2 reused boot_id={boot_id_2}")

    if "PASS - SURVIVED" not in boot2:
        errors.append("boot2 missing 'PASS - SURVIVED' from ramprobe command")

    if not exited_cleanly:
        errors.append("QEMU did not exit cleanly with code 0 after 'shutdown'")

    if errors:
        print("\n[WARM-RESET TEST FAILED]", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print(f"\n[WARM-RESET TEST OK] 3/3 RAM marker slots survived OVMF warm reset (boot_id {boot_id_1} seq=1 -> seq=2)!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
