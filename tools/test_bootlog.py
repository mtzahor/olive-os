#!/usr/bin/env python3
"""Headless QEMU+OVMF end-to-end test suite for Olive OS persistent boot logging.

Verifies:
1. Normal save via 'savelog' -> LOG.TXT created, secret redacted, LOG.OLD rotated
   on second save, and a second writable FAT32 disk is byte-for-byte untouched.
2. Panic save via 'testpanic' -> automatic warm reset, LOG.TXT captures PANIC
   reason and message, second disk untouched.
3. Partial-write recovery via 'testpartial' -> committed prefix + printable
   trailing bytes recovered and flagged PARTIAL.
4. Corrupted checksum via 'testcorrupt' -> ignored safely with no panic, existing
   LOG.TXT untouched, second disk untouched.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SECTOR_SIZE = 512


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_fat32_start_offset(img: bytes) -> int:
    """Locate FAT32 partition start byte offset (supports GPT ESP or superfloppy)."""
    if len(img) >= 1024 and img[512:520] == b"EFI PART":
        lba_entries = struct.unpack_from("<Q", img, 512 + 72)[0]
        num_entries = struct.unpack_from("<I", img, 512 + 80)[0]
        entry_sz = struct.unpack_from("<I", img, 512 + 84)[0]
        base = lba_entries * SECTOR_SIZE
        for i in range(num_entries):
            off = base + i * entry_sz
            type_guid = img[off:off + 16]
            if type_guid == b"\x00" * 16:
                continue
            first_lba = struct.unpack_from("<Q", img, off + 32)[0]
            return first_lba * SECTOR_SIZE
    return 0


def read_fat32_root_file(image_path: Path, filename_83: str) -> bytes | None:
    """Read an 8.3 file from the FAT32 root directory of image_path (zero deps)."""
    img = image_path.read_bytes()
    base = find_fat32_start_offset(img)
    if base + SECTOR_SIZE > len(img):
        return None
    bps = struct.unpack_from("<H", img, base + 11)[0]
    spc = img[base + 13]
    rsvd = struct.unpack_from("<H", img, base + 14)[0]
    num_fats = img[base + 16]
    fat_sz = struct.unpack_from("<I", img, base + 36)[0]
    root_cluster = struct.unpack_from("<I", img, base + 44)[0]
    if bps == 0 or spc == 0 or fat_sz == 0:
        return None

    fat_off = base + rsvd * bps
    data_off = base + (rsvd + num_fats * fat_sz) * bps
    cluster_sz = bps * spc

    def next_cluster(cl: int) -> int:
        val = struct.unpack_from("<I", img, fat_off + cl * 4)[0] & 0x0FFFFFFF
        return val

    def read_chain(cl: int, max_bytes: int | None = None) -> bytes:
        out = bytearray()
        seen: set[int] = set()
        while 2 <= cl < 0x0FFFFFF8 and cl not in seen:
            seen.add(cl)
            coff = data_off + (cl - 2) * cluster_sz
            if coff + cluster_sz > len(img):
                break
            out.extend(img[coff:coff + cluster_sz])
            if max_bytes is not None and len(out) >= max_bytes:
                break
            cl = next_cluster(cl)
        return bytes(out if max_bytes is None else out[:max_bytes])

    stem, ext = filename_83.upper().rsplit(".", 1) if "." in filename_83 else (filename_83.upper(), "")
    target_name = stem.encode("ascii").ljust(8, b" ") + ext.encode("ascii").ljust(3, b" ")

    root_data = read_chain(root_cluster)
    for off in range(0, len(root_data), 32):
        ent = root_data[off:off + 32]
        if len(ent) < 32 or ent[0] == 0x00:
            break
        if ent[0] == 0xE5 or ent[11] == 0x0F or (ent[11] & 0x18):
            continue
        if ent[0:11] == target_name:
            hi = struct.unpack_from("<H", ent, 20)[0]
            lo = struct.unpack_from("<H", ent, 26)[0]
            sz = struct.unpack_from("<I", ent, 28)[0]
            first_cl = (hi << 16) | lo
            if sz == 0:
                return b""
            return read_chain(first_cl, max_bytes=sz)
    return None


def make_other_disk(path: Path) -> None:
    """Create a second writable GPT FAT32 disk with a canary file (no Olive boot files)."""
    canary = path.with_suffix(".txt")
    canary.write_text("CANARY_DO_NOT_MODIFY\n", encoding="utf-8")
    subprocess.run(
        [sys.executable, str(ROOT / "tools" / "mkimage.py"), "-o", str(path), f"CANARY.TXT={canary}"],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    canary.unlink(missing_ok=True)


def _format_rc(rc: int) -> str:
    if rc < 0:
        try:
            return f"{rc} ({signal.Signals(-rc).name})"
        except ValueError:
            pass
    return str(rc)


def run_qemu_sequence(
    ovmf: str,
    boot_img: Path,
    other_img: Path | None,
    stage_actions: list[tuple[int, list[str]]],
    timeout: float = 120.0,
) -> tuple[str, bool]:
    """Run QEMU across warm resets.

    stage_actions: list of (boot_number_1based, commands_to_send_when_desktop_ready).
    The last boot appends 'shutdown' automatically and waits for clean exit 0.
    """
    dbg_fd, dbg_path = tempfile.mkstemp(prefix="olive_bootlog_dbg_", suffix=".log")
    os.close(dbg_fd)
    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35",
        "-accel", "tcg,thread=single",
        "-cpu", "qemu64,+apic",
        "-smp", "4",
        "-m", "512M",
        "-audiodev", "none,id=snd0",
        "-device", "ich9-intel-hda,id=hda0",
        "-device", "hda-duplex,bus=hda0.0,audiodev=snd0",
        "-netdev", "user,id=net0",
        "-device", "e1000e,netdev=net0",
        "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf}",
        "-drive", f"format=raw,file={boot_img},file.locking=off",
    ]
    if other_img is not None:
        cmd += ["-drive", f"format=raw,file={other_img},file.locking=off"]
    cmd += ["-display", "none", "-serial", "stdio", "-d", "cpu_reset,guest_errors", "-D", dbg_path]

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
    action_idx = 0
    cmd_idx = 0
    last_send = 0.0
    shutdown_sent_at: float | None = None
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

            if proc.poll() is not None:
                if shutdown_sent_at is None and unexpected_rc is None:
                    unexpected_rc = proc.returncode
                    unexpected_at = time.monotonic() - start
                break

            desktop_count = full.count("[DESKTOP] Olive GUI online")
            if action_idx < len(stage_actions):
                target_boot, cmds = stage_actions[action_idx]
                if desktop_count >= target_boot and (time.monotonic() - last_send) > 0.45:
                    line = (cmds[cmd_idx] + "\n").encode("ascii")
                    proc.stdin.write(line)
                    proc.stdin.flush()
                    if cmds[cmd_idx] == "shutdown":
                        shutdown_sent_at = time.monotonic()
                    cmd_idx += 1
                    last_send = time.monotonic()
                    if cmd_idx >= len(cmds):
                        action_idx += 1
                        cmd_idx = 0

            if shutdown_sent_at is not None and (time.monotonic() - shutdown_sent_at) > 7.0:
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

    if not exited_cleanly:
        if unexpected_rc is not None and unexpected_at is not None:
            print(f"[BOOTLOG] QEMU exited unexpectedly with returncode={_format_rc(unexpected_rc)} at {unexpected_at:.2f}s", file=sys.stderr)
        if dbg_tail:
            print("--- QEMU debug log (cpu_reset,guest_errors) tail ---", file=sys.stderr)
            print(dbg_tail, file=sys.stderr)

    return full, exited_cleanly


def fail(name: str, msg: str, output: str = "") -> int:
    print(f"[BOOTLOG TEST FAIL] {name}: {msg}", file=sys.stderr)
    if output:
        print("--- tail of QEMU output ---", file=sys.stderr)
        print(output[-2500:], file=sys.stderr)
    return 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ovmf", required=True)
    parser.add_argument("--image", required=True)
    args = parser.parse_args()

    src_img = Path(args.image)
    if not src_img.is_file():
        return fail("setup", f"missing image: {src_img}")

    with tempfile.TemporaryDirectory(prefix="olive_bootlog_") as td:
        d = Path(td)
        other_img = d / "other_disk.img"
        make_other_disk(other_img)
        other_sha_orig = sha256_file(other_img)

        # ---- Scenario 1: Normal save + secret/MAC redaction + LOG.OLD rotation + other disk untouched ----
        print("[BOOTLOG TEST] 1/5 Normal save, LOG.OLD rotation, secret & MAC redaction, second disk untouched...")
        esp1 = d / "esp_normal.img"
        shutil.copy2(src_img, esp1)
        out1, ok1 = run_qemu_sequence(
            args.ovmf, esp1, other_img,
            [(1, ["wifi connect TestNet SuperSecretPass123", "savelog"]),
             (2, ["bootlog", "savelog"]),
             (3, ["bootlog", "shutdown"])],
            timeout=120.0,
        )
        if not ok1:
            return fail("normal_save", "QEMU did not exit cleanly with code 0", out1)
        if not re.search(r"\[PWR\] Flushed \d+ writable volume\(s\) \(\d+ dirty\) and \d+ drive cache\(s\) before reboot", out1):
            return fail("normal_save", "missing [PWR] Flushed summary before reboot", out1)
        if sha256_file(other_img) != other_sha_orig:
            return fail("normal_save", "second disk image was MODIFIED!", out1)
        parts1 = out1.split("Olive Microkernel UEFI Bootloader")
        if len(parts1) < 4:
            return fail("normal_save", f"expected 3 boots, saw {len(parts1) - 1}", out1)
        m_b1 = re.search(r"Mirror ACTIVE \(phys=0x[0-9a-f]+ size=64K boot_id=(0x[0-9a-f]+) seq=1\)", parts1[1])
        m_b2 = re.search(r"Mirror ACTIVE \(phys=0x[0-9a-f]+ size=64K boot_id=(0x[0-9a-f]+) seq=2\)", parts1[2])
        if not m_b1 or not m_b2:
            return fail("normal_save", "missing boot_id/seq markers in serial output", out1)
        bid1, bid2 = m_b1.group(1), m_b2.group(1)
        log_old = read_fat32_root_file(esp1, "LOG.OLD")
        log_txt = read_fat32_root_file(esp1, "LOG.TXT")
        if log_old is None or log_txt is None:
            return fail("normal_save", f"missing LOG.OLD ({log_old is not None}) or LOG.TXT ({log_txt is not None})", out1)
        old_s = log_old.decode("utf-8", errors="replace")
        txt_s = log_txt.decode("utf-8", errors="replace")
        if f"boot_id={bid1}" not in old_s or "reason=CLEAN_REBOOT" not in old_s:
            return fail("normal_save", "LOG.OLD does not contain boot1 log", old_s[:500])
        if "ALL RING-3 CHECKS PASSED" not in old_s:
            return fail("normal_save", "LOG.OLD missing early boot klog lines", old_s[:500])
        if "SuperSecretPass123" in old_s or "SuperSecretPass123" in txt_s:
            return fail("normal_save", "Wi-Fi password LEAKED into boot log!", old_s)
        if "wifi connect TestNet [REDACTED]" not in old_s:
            return fail("normal_save", "missing redacted wifi connect line in LOG.OLD", old_s[-500:])
        mac_re = re.compile(r"(?<![0-9a-fA-F:-])([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}(?![0-9a-fA-F:-])")
        if "52:54:00:12:34:56" in old_s or "52:54:00:12:34:56" in txt_s:
            return fail("normal_save", "NIC MAC address LEAKED into boot log!", old_s)
        if mac_re.search(old_s) or mac_re.search(txt_s):
            return fail("normal_save", "unredacted MAC address found in boot log!", old_s)
        if "mac=[REDACTED-MAC]" not in old_s:
            return fail("normal_save", "missing redacted MAC line in LOG.OLD", old_s[:1000])
        if f"boot_id={bid2}" not in txt_s or "seq=2" not in txt_s or "reason=CLEAN_REBOOT" not in txt_s:
            return fail("normal_save", "LOG.TXT does not contain boot2 log", txt_s[:500])
        print(f"  [OK] LOG.OLD={len(log_old)}B (boot1 {bid1}), LOG.TXT={len(log_txt)}B (boot2 {bid2}), password & MAC redacted, other disk unchanged")

        # ---- Scenario 2: Panic save + second disk untouched ----
        print("[BOOTLOG TEST] 2/5 Panic save + automatic warm reset + second disk untouched...")
        esp2 = d / "esp_panic.img"
        shutil.copy2(src_img, esp2)
        out2, ok2 = run_qemu_sequence(
            args.ovmf, esp2, other_img,
            [(1, ["testpanic"]),
             (2, ["bootlog", "shutdown"])],
            timeout=90.0,
        )
        if not ok2:
            return fail("panic_save", "QEMU did not exit cleanly with code 0", out2)
        if sha256_file(other_img) != other_sha_orig:
            return fail("panic_save", "second disk image was MODIFIED!", out2)
        panic_log = read_fat32_root_file(esp2, "LOG.TXT")
        if panic_log is None:
            return fail("panic_save", "LOG.TXT missing after panic warm reset", out2)
        panic_s = panic_log.decode("utf-8", errors="replace")
        if "reason=PANIC" not in panic_s or "[PANIC] test panic requested" not in panic_s:
            return fail("panic_save", "LOG.TXT missing PANIC reason/message", panic_s)
        print(f"  [OK] LOG.TXT={len(panic_log)}B captured kernel panic after auto warm reset, other disk unchanged")

        # ---- Scenario 3: Partial-write recovery ----
        print("[BOOTLOG TEST] 3/5 Partly written log recovery...")
        esp3 = d / "esp_partial.img"
        shutil.copy2(src_img, esp3)
        out3, ok3 = run_qemu_sequence(
            args.ovmf, esp3, other_img,
            [(1, ["testpartial"]),
             (2, ["bootlog", "shutdown"])],
            timeout=90.0,
        )
        if not ok3:
            return fail("partial_save", "QEMU did not exit cleanly with code 0", out3)
        if sha256_file(other_img) != other_sha_orig:
            return fail("partial_save", "second disk image was MODIFIED!", out3)
        part_log = read_fat32_root_file(esp3, "LOG.TXT")
        if part_log is None:
            return fail("partial_save", "LOG.TXT missing after partial warm reset", out3)
        part_s = part_log.decode("utf-8", errors="replace")
        if "reason=PARTIAL" not in part_s or "[PARTIAL LOG:" not in part_s or "PARTIAL_TAIL_LINE_ALIVE" not in part_s:
            return fail("partial_save", "partial recovery did not preserve trailing line", part_s[-800:])
        if "ALL RING-3 CHECKS PASSED" not in part_s:
            return fail("partial_save", "partial recovery lost committed prefix", part_s[:500])
        print(f"  [OK] LOG.TXT={len(part_log)}B recovered committed prefix + trailing partial line")

        # ---- Scenario 4: Corrupted checksum ignored safely (existing LOG.TXT untouched) ----
        print("[BOOTLOG TEST] 4/5 Corrupted checksum ignored safely (no disk write)...")
        orig_log_bytes = part_log
        out4, ok4 = run_qemu_sequence(
            args.ovmf, esp3, other_img,
            [(1, ["testcorrupt"]),
             (2, ["bootlog", "shutdown"])],
            timeout=90.0,
        )
        if not ok4:
            return fail("corrupt_ignore", "QEMU did not exit cleanly with code 0", out4)
        if sha256_file(other_img) != other_sha_orig:
            return fail("corrupt_ignore", "second disk image was MODIFIED!", out4)
        if "[OLIVE BOOT] Boot log ignored: payload CRC32 mismatch" not in out4:
            return fail("corrupt_ignore", "loader did not report corrupted checksum rejection", out4)
        if "[PANIC]" in out4:
            return fail("corrupt_ignore", "unexpected kernel panic on corrupted log", out4)
        after_log_bytes = read_fat32_root_file(esp3, "LOG.TXT")
        if after_log_bytes != orig_log_bytes:
            return fail("corrupt_ignore", "existing LOG.TXT was modified despite bad checksum!", out4)
        print("  [OK] Corrupted log safely ignored; existing LOG.TXT and other disk byte-for-byte unchanged")

        # ---- Scenario 5: Desktop-only freeze watchdog ----
        print("[BOOTLOG TEST] 5/5 Desktop-only freeze watchdog (kernel alive, auto warm reset)...")
        esp5 = d / "esp_wdt_desktop.img"
        shutil.copy2(src_img, esp5)
        out5, ok5 = run_qemu_sequence(
            args.ovmf, esp5, other_img,
            [(1, ["testfreezedesktop"]),
             (2, ["bootlog", "shutdown"])],
            timeout=110.0,
        )
        if not ok5:
            return fail("desktop_watchdog", "QEMU did not exit cleanly with code 0 after watchdog reset", out5)
        if sha256_file(other_img) != other_sha_orig:
            return fail("desktop_watchdog", "second disk image was MODIFIED!", out5)
        wd_log = read_fat32_root_file(esp5, "LOG.TXT")
        if wd_log is None:
            return fail("desktop_watchdog", "LOG.TXT missing after desktop watchdog reset", out5)
        wd_s = wd_log.decode("utf-8", errors="replace")
        if "reason=WATCHDOG" not in wd_s:
            return fail("desktop_watchdog", "LOG.TXT missing reason=WATCHDOG", wd_s[-1000:])
        if "[DESKTOP] Test freeze requested" not in wd_s:
            return fail("desktop_watchdog", "LOG.TXT missing desktop test freeze marker", wd_s[-1000:])
        m_wd = re.search(r"\[WATCHDOG\] Desktop hang detected .*?kernel_pets=(\d+).*?commit=([^\s)]+)", wd_s)
        if not m_wd:
            return fail("desktop_watchdog", "LOG.TXT missing desktop watchdog hang message", wd_s[-1000:])
        kpets = int(m_wd.group(1))
        if kpets < 2:
            return fail("desktop_watchdog", f"expected kernel_pets >= 2 while desktop froze, got {kpets}", wd_s[-1000:])
        print(f"  [OK] LOG.TXT={len(wd_log)}B captured desktop-only hang (kernel_pets={kpets}, commit={m_wd.group(2)})")

    print("\n[BOOTLOG TEST OK] All persistent boot log scenarios passed (normal/rotate/redact+MAC, panic, partial, corrupt, desktop watchdog, second-disk isolation)!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
