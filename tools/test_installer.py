#!/usr/bin/env python3
"""Automated QEMU end-to-end test for Linux-safe dual-boot install & FAT32 persistence."""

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
import uuid
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkimage

SECTOR_SIZE = 512
DISK_MIB = 256
GPT_ENTRY_COUNT = 128
GPT_ENTRY_SIZE = 128
GPT_ENTRY_SECTORS = (GPT_ENTRY_COUNT * GPT_ENTRY_SIZE) // SECTOR_SIZE

ESP_GUID = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
LINUX_FS_GUID = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4")

P1_START = 2048
P1_SECTORS = (64 * 1024 * 1024) // SECTOR_SIZE  # 131072
P1_END = P1_START + P1_SECTORS - 1

P2_START = P1_END + 1
P2_SECTORS = (64 * 1024 * 1024) // SECTOR_SIZE  # 131072
P2_END = P2_START + P2_SECTORS - 1

UBUNTU_GRUB_CANARY = b"LINUX_UBUNTU_GRUB_CANARY\n"
FALLBACK_BOOTX64_CANARY = b"LINUX_GRUB_FALLBACK_DO_NOT_TOUCH\n"
LINUX_CONF_CANARY = b"title Linux\nlinux /vmlinuz\n"


def lfn_checksum(short11: bytes) -> int:
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def make_lfn_entries(name: str, short11: bytes) -> list[bytes]:
    enc = name.encode("utf-16le") + b"\x00\x00"
    n_ents = (len(name) + 13) // 13
    chk = lfn_checksum(short11)
    offs = (1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)
    out = []
    for i in range(n_ents, 0, -1):
        ent = bytearray([0xFF] * 32)
        seq = i | (0x40 if i == n_ents else 0)
        ent[0] = seq
        ent[11] = 0x0F
        ent[12] = 0
        ent[13] = chk
        ent[26] = 0
        ent[27] = 0
        start = (i - 1) * 13 * 2
        for k, off in enumerate(offs):
            pos = start + k * 2
            if pos + 2 <= len(enc):
                ent[off : off + 2] = enc[pos : pos + 2]
            else:
                break
        out.append(bytes(ent))
    return out


class LfnFat32Builder(mkimage.Fat32Builder):
    def add_file_any(self, fat_path: str, data: bytes) -> None:
        parts = [p for p in fat_path.strip("/").split("/") if p]
        parent = self.root_cluster
        for comp in parts[:-1]:
            parent = self._ensure_dir_any(parent, comp)
        name = parts[-1]
        short_ok = False
        try:
            short = mkimage.make_short_name(name)
            short_ok = (name == name.upper())
        except ValueError:
            short_ok = False
        if not short_ok:
            stem = "".join(c for c in name.rsplit(".", 1)[0].upper() if c.isalnum())[:6] or "FILE"
            ext = (name.rsplit(".", 1)[1].upper()[:3] if "." in name else "").ljust(3, " ")
            short = f"{stem}~1".ljust(8, " ").encode("ascii")[:8] + ext.encode("ascii")[:3]
            for e in make_lfn_entries(name, short):
                self.dir_entries[parent].append(e)

        first_cluster = 0
        if data:
            n_clusters = (len(data) + self.bytes_per_cluster - 1) // self.bytes_per_cluster
            prev = 0
            for i in range(n_clusters):
                c = self._alloc_cluster()
                if i == 0:
                    first_cluster = c
                else:
                    self.fat[prev] = c
                prev = c
                chunk = data[i * self.bytes_per_cluster : (i + 1) * self.bytes_per_cluster]
                self.clusters[c][: len(chunk)] = chunk
        self.dir_entries[parent].append(mkimage.make_dir_entry(short, 0x20, first_cluster, len(data)))

    def _ensure_dir_any(self, parent: int, comp: str) -> int:
        try:
            short = mkimage.make_short_name(comp)
            is_exact = (comp == comp.upper())
        except ValueError:
            is_exact = False
            stem = "".join(c for c in comp.upper() if c.isalnum())[:6] or "DIR"
            short = f"{stem}~1".ljust(8, " ").encode("ascii")[:8] + b"   "
        for ent in self.dir_entries[parent]:
            if ent[11] != 0x0F and ent[:11] == short and (ent[11] & 0x10):
                hi = struct.unpack_from("<H", ent, 20)[0]
                lo = struct.unpack_from("<H", ent, 26)[0]
                return (hi << 16) | lo
        found = self._alloc_cluster()
        self.dir_entries[found] = [
            mkimage.make_dir_entry(mkimage.make_short_name("."), 0x10, found, 0),
            mkimage.make_dir_entry(mkimage.make_short_name(".."), 0x10, 0 if parent == 2 else parent, 0),
        ]
        if not is_exact:
            for e in make_lfn_entries(comp, short):
                self.dir_entries[parent].append(e)
        self.dir_entries[parent].append(mkimage.make_dir_entry(short, 0x10, found, 0))
        return found


def create_simulated_linux_disk(path: Path) -> dict[str, object]:
    """Create a 256 MiB simulated Linux GPT disk with ESP, ext4 canary, and 126 MiB free tail gap."""
    total_lbas = (DISK_MIB * 1024 * 1024) // SECTOR_SIZE
    first_usable = 2 + GPT_ENTRY_SECTORS
    last_usable = total_lbas - 2 - GPT_ENTRY_SECTORS

    # Partition 1: EFI System Partition with Ubuntu GRUB + fallback BOOTX64 + systemd-boot linux.conf
    fat = LfnFat32Builder(P1_SECTORS, volume_label="LINUXESP")
    fat.add_file_any("EFI/ubuntu/grubx64.efi", UBUNTU_GRUB_CANARY)
    fat.add_file_any("EFI/BOOT/BOOTX64.EFI", FALLBACK_BOOTX64_CANARY)
    fat.add_file_any("loader/entries/linux.conf", LINUX_CONF_CANARY)
    esp_bytes = fat.build()
    # Fix hidden sectors to match P1_START in BPB + backup BPB
    struct.pack_into("<I", esp_bytes, 28, P1_START)
    struct.pack_into("<I", esp_bytes, 6 * SECTOR_SIZE + 28, P1_START)

    # Partition 2: Deterministic Linux ext4 canary
    p2_size = P2_SECTORS * SECTOR_SIZE
    pattern = bytes((i * 37 + 13) & 0xFF for i in range(4096))
    ext4 = bytearray(pattern * (p2_size // 4096))
    struct.pack_into("<H", ext4, 1080, 0xEF53)
    ext4[0:16] = b"OLIVE_EXT4_GUARD"
    ext4_sha = hashlib.sha256(ext4).hexdigest()

    disk = bytearray(total_lbas * SECTOR_SIZE)

    # Protective MBR
    mbr = bytearray(SECTOR_SIZE)
    struct.pack_into("<BBBBBBBBII", mbr, 446, 0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF, 1, total_lbas - 1)
    mbr[510:512] = b"\x55\xAA"
    disk[0:SECTOR_SIZE] = mbr

    entries = bytearray(GPT_ENTRY_COUNT * GPT_ENTRY_SIZE)
    struct.pack_into(
        "<16s16sQQQ72s", entries, 0,
        ESP_GUID.bytes_le, uuid.UUID("B1170001-0001-4000-8000-000000000001").bytes_le,
        P1_START, P1_END, 0, "EFI System".encode("utf-16le").ljust(72, b"\x00"),
    )
    struct.pack_into(
        "<16s16sQQQ72s", entries, GPT_ENTRY_SIZE,
        LINUX_FS_GUID.bytes_le, uuid.UUID("B1170001-0001-4000-8000-000000000002").bytes_le,
        P2_START, P2_END, 0, "Linux Root".encode("utf-16le").ljust(72, b"\x00"),
    )
    ent_crc = zlib.crc32(entries) & 0xFFFFFFFF
    disk_guid = uuid.UUID("B1170001-0001-4000-8000-000000000000")

    def make_hdr(cur: int, bak: int, ent_lba: int) -> bytes:
        hdr = bytearray(SECTOR_SIZE)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII", hdr, 0,
            b"EFI PART", 0x00010000, 92, 0, 0,
            cur, bak, first_usable, last_usable,
            disk_guid.bytes_le, ent_lba, GPT_ENTRY_COUNT, GPT_ENTRY_SIZE, ent_crc,
        )
        struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
        return bytes(hdr)

    bak_ent_lba = total_lbas - 1 - GPT_ENTRY_SECTORS
    disk[1 * SECTOR_SIZE : 2 * SECTOR_SIZE] = make_hdr(1, total_lbas - 1, 2)
    disk[2 * SECTOR_SIZE : (2 + GPT_ENTRY_SECTORS) * SECTOR_SIZE] = entries
    disk[bak_ent_lba * SECTOR_SIZE : (bak_ent_lba + GPT_ENTRY_SECTORS) * SECTOR_SIZE] = entries
    disk[(total_lbas - 1) * SECTOR_SIZE : total_lbas * SECTOR_SIZE] = make_hdr(total_lbas - 1, 1, bak_ent_lba)

    disk[P1_START * SECTOR_SIZE : (P1_END + 1) * SECTOR_SIZE] = esp_bytes
    disk[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE] = ext4

    path.write_bytes(disk)
    return {"ext4_sha256": ext4_sha, "total_lbas": total_lbas}


def parse_gpt(disk: bytes) -> tuple[bool, str, list[dict[str, object]]]:
    total_lbas = len(disk) // SECTOR_SIZE
    phdr = disk[SECTOR_SIZE : 2 * SECTOR_SIZE]
    bhdr = disk[(total_lbas - 1) * SECTOR_SIZE : total_lbas * SECTOR_SIZE]
    for label, hdr in (("primary", phdr), ("backup", bhdr)):
        if hdr[:8] != b"EFI PART":
            return False, f"{label} GPT signature missing", []
        hsz = struct.unpack_from("<I", hdr, 12)[0]
        want_crc = struct.unpack_from("<I", hdr, 16)[0]
        tmp = bytearray(hdr[:hsz])
        struct.pack_into("<I", tmp, 16, 0)
        got_crc = zlib.crc32(tmp) & 0xFFFFFFFF
        if got_crc != want_crc:
            return False, f"{label} GPT header CRC mismatch ({got_crc:#x} != {want_crc:#x})", []
        ent_lba = struct.unpack_from("<Q", hdr, 72)[0]
        num_ent = struct.unpack_from("<I", hdr, 80)[0]
        ent_sz = struct.unpack_from("<I", hdr, 84)[0]
        want_ecrc = struct.unpack_from("<I", hdr, 88)[0]
        ebytes = disk[ent_lba * SECTOR_SIZE : ent_lba * SECTOR_SIZE + num_ent * ent_sz]
        got_ecrc = zlib.crc32(ebytes) & 0xFFFFFFFF
        if got_ecrc != want_ecrc:
            return False, f"{label} GPT entry CRC mismatch ({got_ecrc:#x} != {want_ecrc:#x})", []

    ent_lba = struct.unpack_from("<Q", phdr, 72)[0]
    num_ent = struct.unpack_from("<I", phdr, 80)[0]
    ent_sz = struct.unpack_from("<I", phdr, 84)[0]
    parts: list[dict[str, object]] = []
    for i in range(num_ent):
        off = ent_lba * SECTOR_SIZE + i * ent_sz
        ent = disk[off : off + ent_sz]
        if ent[:16] == b"\x00" * 16:
            continue
        fl, ll = struct.unpack_from("<QQ", ent, 32)
        name = ent[56:128].decode("utf-16le", errors="replace").split("\x00", 1)[0]
        parts.append({"idx": i + 1, "tguid": ent[:16], "first": fl, "last": ll, "name": name})
    return True, "ok", parts


class Fat32Reader:
    def __init__(self, part: bytes) -> None:
        self.part = part
        self.bps, self.spc, self.resv, self.nfats = struct.unpack_from("<HBHB", part, 11)
        self.fatsz = struct.unpack_from("<I", part, 36)[0]
        self.root_clus = struct.unpack_from("<I", part, 44)[0]
        self.clus_bytes = self.bps * self.spc
        self.fat_off = self.resv * self.bps
        self.data_off = (self.resv + self.nfats * self.fatsz) * self.bps

    def _next(self, c: int) -> int:
        return struct.unpack_from("<I", self.part, self.fat_off + c * 4)[0] & 0x0FFFFFFF

    def _read_chain(self, c: int, limit: int | None = None) -> bytes:
        out = bytearray()
        hops = 0
        while 2 <= c < 0x0FFFFFF8 and hops < 65536:
            off = self.data_off + (c - 2) * self.clus_bytes
            out.extend(self.part[off : off + self.clus_bytes])
            if limit is not None and len(out) >= limit:
                return bytes(out[:limit])
            c = self._next(c)
            hops += 1
        return bytes(out[:limit] if limit is not None else out)

    def _list(self, dir_c: int) -> dict[str, tuple[bool, int, int]]:
        raw = self._read_chain(dir_c)
        entries: dict[str, tuple[bool, int, int]] = {}
        lfn_parts: dict[int, str] = {}
        for off in range(0, len(raw), 32):
            e = raw[off : off + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                lfn_parts.clear()
                continue
            attr = e[11]
            if attr == 0x0F:
                seq = e[0]
                if seq & 0x40:
                    lfn_parts.clear()
                idx = seq & 0x3F
                chars = e[1:11] + e[14:26] + e[28:32]
                lfn_parts[idx] = chars.decode("utf-16le", errors="ignore").split("\x00", 1)[0]
                continue
            if attr & 0x08:
                lfn_parts.clear()
                continue
            if lfn_parts:
                name = "".join(lfn_parts[k] for k in sorted(lfn_parts)).strip("\uffff")
            else:
                stem = e[:8].decode("ascii", errors="ignore").rstrip(" ")
                ext = e[8:11].decode("ascii", errors="ignore").rstrip(" ")
                name = f"{stem}.{ext}" if ext else stem
            lfn_parts.clear()
            clus = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
            size = struct.unpack_from("<I", e, 28)[0]
            entries[name.lower()] = (bool(attr & 0x10), clus, size)
        return entries

    def read_file(self, path: str) -> bytes | None:
        comps = [p.lower() for p in path.strip("/").split("/") if p]
        cur = self.root_clus
        for i, comp in enumerate(comps):
            ents = self._list(cur)
            if comp not in ents:
                return None
            is_dir, clus, size = ents[comp]
            if i + 1 == len(comps):
                if is_dir:
                    return None
                return self._read_chain(clus, size)
            if not is_dir:
                return None
            cur = clus
        return None


def run_qemu(ovmf: str, boot_img: Path, target_img: Path, cmds: list[str], timeout: float) -> tuple[str, bool]:
    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35,accel=tcg",
        "-cpu", "qemu64,+apic,+x2apic",
        "-smp", "4",
        "-m", "512M",
        "-audiodev", "none,id=snd0",
        "-device", "ich9-intel-hda,id=hda0",
        "-device", "hda-duplex,bus=hda0.0,audiodev=snd0",
        "-drive", f"id=ufs0,if=none,format=raw,readonly=off,file.locking=off,file={target_img}",
        "-device", "ufs,id=ufsc0",
        "-device", "ufs-lu,bus=ufsc0,drive=ufs0,lun=0",
        "-netdev", "user,id=net0",
        "-device", "e1000e,netdev=net0",
        "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf}",
        "-drive", f"format=raw,file={boot_img},snapshot=on,file.locking=off",
        "-display", "none",
        "-serial", "stdio",
        "-no-reboot",
    ]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
    chunks: list[str] = []
    full = ""
    start = time.monotonic()
    idx = 0
    sent_shutdown_at: float | None = None
    last_send = 0.0
    exited_ok = False
    try:
        assert proc.stdout is not None and proc.stdin is not None
        fd = proc.stdout.fileno()
        while time.monotonic() - start < timeout:
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                raw = os.read(fd, 65536)
                if not raw:
                    break
                chunks.append(raw.decode("utf-8", errors="replace"))
                full = "".join(chunks)
            if proc.poll() is not None:
                break
            if "[DESKTOP] Olive GUI online" in full and idx < len(cmds):
                gap = 0.9 if idx == 0 else (1.0 if cmds[idx] != "shutdown" else 0.6)
                if idx > 0 and cmds[idx - 1].startswith("stortest"):
                    if "[STORTEST]" not in full:
                        continue
                if time.monotonic() - last_send >= gap:
                    c = cmds[idx]
                    proc.stdin.write((c + "\n").encode("ascii"))
                    proc.stdin.flush()
                    if c == "shutdown":
                        sent_shutdown_at = time.monotonic()
                    idx += 1
                    last_send = time.monotonic()
            if sent_shutdown_at is not None and time.monotonic() - sent_shutdown_at > 10.0:
                break
        if sent_shutdown_at is not None:
            try:
                exited_ok = (proc.wait(timeout=6.0) == 0)
            except subprocess.TimeoutExpired:
                exited_ok = False
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    return full, exited_ok


def fail(msg: str, out: str = "") -> int:
    print(f"[INSTALLER TEST FAIL] {msg}", file=sys.stderr)
    if out:
        print("--- QEMU tail ---", file=sys.stderr)
        print(out[-2500:], file=sys.stderr)
    return 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ovmf", required=True)
    parser.add_argument("--image", required=True)
    args = parser.parse_args()

    build_dir = Path(args.image).resolve().parent
    with tempfile.TemporaryDirectory(prefix="olive_inst_") as td:
        target = Path(td) / "linux_laptop.img"
        meta = create_simulated_linux_disk(target)
        orig_ext4_sha = meta["ext4_sha256"]

        print("[INSTALLER TEST] 1/3 Boot 1: guards, GPT create, FAT32 RW, /EFI/OLIVE/ install...")
        out1, ok1 = run_qemu(args.ovmf, Path(args.image), target, ["partls 0", "stortest 0", "shutdown"], timeout=180.0)
        if not ok1:
            return fail("Boot 1 did not exit cleanly with code 0", out1)
        if "[STORTEST] PASS" not in out1:
            return fail("Boot 1 did not report [STORTEST] PASS", out1)

        print("[INSTALLER TEST] 2/3 Host binary verification of GPT, Linux ext4 & ESP files...")
        disk = target.read_bytes()
        got_ext4_sha = hashlib.sha256(disk[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE]).hexdigest()
        if got_ext4_sha != orig_ext4_sha:
            return fail(f"LINUX EXT4 PARTITION WAS MODIFIED! {got_ext4_sha} != {orig_ext4_sha}")

        gok, gmsg, parts = parse_gpt(disk)
        if not gok:
            return fail(f"GPT validation failed: {gmsg}")
        if len(parts) != 3:
            return fail(f"Expected 3 GPT partitions, found {len(parts)}: {parts}")

        p1 = parts[0]
        p3 = parts[2]
        esp = Fat32Reader(disk[int(p1["first"]) * SECTOR_SIZE : (int(p1["last"]) + 1) * SECTOR_SIZE])
        if esp.read_file("/EFI/ubuntu/grubx64.efi") != UBUNTU_GRUB_CANARY:
            return fail("Ubuntu grubx64.efi was modified or missing!")
        if esp.read_file("/EFI/BOOT/BOOTX64.EFI") != FALLBACK_BOOTX64_CANARY:
            return fail("Non-Olive fallback BOOTX64.EFI was overwritten!")
        if esp.read_file("/loader/entries/linux.conf") != LINUX_CONF_CANARY:
            return fail("Linux systemd-boot entry was modified or missing!")

        for fat_p, host_name in (
            ("/EFI/OLIVE/BOOTX64.EFI", "BOOTX64.EFI"),
            ("/EFI/OLIVE/KERNEL.ELF", "kernel.elf"),
            ("/EFI/OLIVE/APPS.ELF", "apps.elf"),
        ):
            want = (build_dir / host_name).read_bytes()
            got = esp.read_file(fat_p)
            if got != want:
                return fail(f"{fat_p} mismatch (got {None if got is None else len(got)}B, want {len(want)}B)")

        olive_conf = esp.read_file("/loader/entries/olive-os.conf")
        if olive_conf is None or b"/EFI/OLIVE/BOOTX64.EFI" not in olive_conf:
            return fail("olive-os.conf missing or invalid")

        p3_fs = Fat32Reader(disk[int(p3["first"]) * SECTOR_SIZE : (int(p3["last"]) + 1) * SECTOR_SIZE])
        if p3_fs.read_file("/OLIVEOS.TAG") is None:
            return fail("p3 missing /OLIVEOS.TAG")
        pcheck = p3_fs.read_file("/OliveNotes/PersistCheck.txt")
        if pcheck != b"PERSISTENT_OLIVE_DATA_OK\n":
            return fail(f"p3 PersistCheck.txt mismatch: {pcheck!r}")

        print("[INSTALLER TEST] 3/3 Boot 2: verify /mnt/olive persistence across reboot...")
        out2, ok2 = run_qemu(args.ovmf, Path(args.image), target, ["cat /mnt/olive/OliveNotes/PersistCheck.txt", "shutdown"], timeout=90.0)
        if not ok2:
            return fail("Boot 2 did not exit cleanly with code 0", out2)
        if "PERSISTENT_OLIVE_DATA_OK" not in out2:
            return fail("Boot 2 failed to read persisted file from /mnt/olive", out2)

    print("[INSTALLER TEST] PASS: Linux ext4 & ESP untouched, dual GPT valid, Olive installed & persisted across reboot!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
