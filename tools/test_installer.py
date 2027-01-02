#!/usr/bin/env python3
"""Automated QEMU end-to-end tests for Linux-safe dual-boot install, guards, and concurrent FAT32."""

from __future__ import annotations

import argparse
import hashlib
import os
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
BASIC_DATA_GUID = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")

P1_START = 2048
P1_SECTORS = (64 * 1024 * 1024) // SECTOR_SIZE  # 131072
P1_END = P1_START + P1_SECTORS - 1

P2_START = P1_END + 1
P2_SECTORS = (64 * 1024 * 1024) // SECTOR_SIZE  # 131072
P2_END = P2_START + P2_SECTORS - 1

P3_START = P2_END + 1
P3_SECTORS = (64 * 1024 * 1024) // SECTOR_SIZE  # 131072
P3_END = P3_START + P3_SECTORS - 1

UBUNTU_GRUB_CANARY = b"LINUX_UBUNTU_GRUB_CANARY\n"
FALLBACK_BOOTX64_CANARY = b"LINUX_GRUB_FALLBACK_DO_NOT_TOUCH\n"
LINUX_CONF_CANARY = b"title Linux\nlinux /vmlinuz\n"

INSTALL_SENTINEL_PATH = "OLIVE_DISPOSABLE_TEST_DISK.TAG"
INSTALL_SENTINEL_BODY = b"OLIVE_QEMU_DISPOSABLE_TEST_IMAGE\n"
GUARD_SENTINEL_PATH = "OLIVE_GUARD_DISPOSABLE_IMAGE.TAG"
GUARD_SENTINEL_BODY = b"OLIVE_QEMU_GUARD_TEST_ONLY\n"


def lfn_checksum(short11: bytes) -> int:
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def make_lfn_entries(name: str, short11: bytes) -> list[bytes]:
    enc = name.encode("utf-16le") + b"\x00\x00"
    n_ents = (len(name) + 12) // 13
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
    def _unique_short(self, parent: int, name: str, is_dir: bool) -> bytes:
        existing = {ent[:11] for ent in self.dir_entries[parent] if ent[11] != 0x0F}
        if "." in name and not is_dir:
            raw_stem, raw_ext = name.rsplit(".", 1)
        else:
            raw_stem, raw_ext = name, ""
        stem = "".join(c for c in raw_stem.upper() if c.isalnum() or c in "_-")[:6] or ("DIR" if is_dir else "FILE")
        ext = "".join(c for c in raw_ext.upper() if c.isalnum())[:3].ljust(3, " ")
        for n in range(1, 999):
            suffix = f"~{n}"
            short_stem = (stem[: 8 - len(suffix)] + suffix).ljust(8, " ")
            cand = (short_stem + ext).encode("ascii")[:11]
            if cand not in existing:
                return cand
        raise RuntimeError(f"Could not allocate unique 8.3 alias for {name!r}")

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
            short = self._unique_short(parent, name, False)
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
        # Check existing directories (both 8.3 short names and LFN entries)
        lfn_parts: dict[int, str] = {}
        for ent in self.dir_entries[parent]:
            attr = ent[11]
            if attr == 0x0F:
                seq = ent[0]
                if seq & 0x40:
                    lfn_parts.clear()
                idx = seq & 0x3F
                chars = ent[1:11] + ent[14:26] + ent[28:32]
                lfn_parts[idx] = chars.decode("utf-16le", errors="ignore").split("\x00", 1)[0]
                continue
            if lfn_parts:
                name = "".join(lfn_parts[k] for k in sorted(lfn_parts)).strip("\uffff")
            else:
                stem = ent[:8].decode("ascii", errors="ignore").rstrip(" ")
                ext = ent[8:11].decode("ascii", errors="ignore").rstrip(" ")
                name = f"{stem}.{ext}" if ext else stem
            lfn_parts.clear()
            if (attr & 0x10) and name.lower() == comp.lower():
                hi = struct.unpack_from("<H", ent, 20)[0]
                lo = struct.unpack_from("<H", ent, 26)[0]
                return (hi << 16) | lo

        try:
            short = mkimage.make_short_name(comp)
            is_exact = (comp == comp.upper())
        except ValueError:
            is_exact = False
            short = None
        if short is None or not is_exact:
            short = self._unique_short(parent, comp, True)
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

    def add_zero_filler_leaving(self, leave_free: int) -> None:
        """Consume all free data clusters except `leave_free` using sparse-friendly zero files."""
        self._pack_directories()
        avail = self.total_clusters - (len(self.fat) - 2)
        if leave_free < 0 or leave_free > avail:
            raise ValueError(f"leave_free={leave_free} out of range (avail={avail})")
        need = avail - leave_free
        idx = 0
        while need > 0:
            chunk = min(need, 45000)
            first_c = len(self.fat)
            for k in range(chunk):
                c = first_c + k
                if c >= self.total_clusters + 2:
                    raise RuntimeError("FAT32 filler out of space")
                self.fat.append(0x0FFFFFFF if k + 1 == chunk else c + 1)
            short = f"FILLER{idx} BIN".encode("ascii")
            self.dir_entries[self.root_cluster].append(
                mkimage.make_dir_entry(short, 0x20, first_c, chunk * self.bytes_per_cluster)
            )
            need -= chunk
            idx += 1

    def _pack_directories(self) -> None:
        # Handle already-packed directories idempotently when add_zero_filler_leaving ran
        if getattr(self, "_olive_packed", False):
            # Only append newly added root entries into free slots of root cluster
            rc = self.root_cluster
            buf = self.clusters[rc]
            existing_slots = 0
            while existing_slots < self.bytes_per_cluster // 32 and buf[existing_slots * 32] != 0:
                existing_slots += 1
            for ent in self.dir_entries[rc][existing_slots:]:
                off = existing_slots * 32
                if off + 32 > self.bytes_per_cluster:
                    raise RuntimeError("Root directory full during filler append")
                buf[off : off + 32] = ent
                existing_slots += 1
            return
        super()._pack_directories()
        self._olive_packed = True


def create_simulated_linux_disk(
    path: Path,
    sentinel_path: str | None = None,
    sentinel_data: bytes | None = None,
    corrupt_gpt_entries: bool = False,
    esp_extra_files: dict[str, bytes] | None = None,
    data_files: dict[str, bytes] | None = None,
    data_leave_free_clusters: int | None = None,
) -> dict[str, object]:
    """Create a 256 MiB simulated Linux GPT disk with ESP, ext4 canary, optional Olive Data, and free tail gap."""
    total_lbas = (DISK_MIB * 1024 * 1024) // SECTOR_SIZE
    first_usable = 2 + GPT_ENTRY_SECTORS
    last_usable = total_lbas - 2 - GPT_ENTRY_SECTORS

    fat = LfnFat32Builder(P1_SECTORS, volume_label="LINUXESP")
    fat.add_file_any("EFI/ubuntu/grubx64.efi", UBUNTU_GRUB_CANARY)
    fat.add_file_any("EFI/BOOT/BOOTX64.EFI", FALLBACK_BOOTX64_CANARY)
    fat.add_file_any("loader/entries/linux.conf", LINUX_CONF_CANARY)
    if sentinel_path and sentinel_data is not None:
        fat.add_file_any(sentinel_path, sentinel_data)
    if esp_extra_files:
        for fp, data in esp_extra_files.items():
            fat.add_file_any(fp, data)
    esp_bytes = fat.build()
    struct.pack_into("<I", esp_bytes, 28, P1_START)
    struct.pack_into("<I", esp_bytes, 6 * SECTOR_SIZE + 28, P1_START)

    p2_size = P2_SECTORS * SECTOR_SIZE
    pattern = bytes((i * 37 + 13) & 0xFF for i in range(4096))
    ext4 = bytearray(pattern * (p2_size // 4096))
    struct.pack_into("<H", ext4, 1080, 0xEF53)
    ext4[0:16] = b"OLIVE_EXT4_GUARD"
    ext4_sha = hashlib.sha256(ext4).hexdigest()

    disk = bytearray(total_lbas * SECTOR_SIZE)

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
    p3_bytes: bytes | None = None
    if data_files is not None:
        dfat = LfnFat32Builder(P3_SECTORS, volume_label="OLIVE-DATA")
        for fp, data in data_files.items():
            dfat.add_file_any(fp, data)
        if data_leave_free_clusters is not None:
            dfat.add_zero_filler_leaving(data_leave_free_clusters)
        p3_bytes = dfat.build()
        struct.pack_into("<I", p3_bytes, 28, P3_START)
        struct.pack_into("<I", p3_bytes, 6 * SECTOR_SIZE + 28, P3_START)
        struct.pack_into(
            "<16s16sQQQ72s", entries, GPT_ENTRY_SIZE * 2,
            BASIC_DATA_GUID.bytes_le, uuid.UUID("B1170001-0001-4000-8000-000000000003").bytes_le,
            P3_START, P3_END, 0, "Olive OS Data".encode("utf-16le").ljust(72, b"\x00"),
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
    if corrupt_gpt_entries:
        corrupted = bytearray(entries)
        corrupted[60] ^= 0x01
        disk[2 * SECTOR_SIZE : (2 + GPT_ENTRY_SECTORS) * SECTOR_SIZE] = corrupted
    else:
        disk[2 * SECTOR_SIZE : (2 + GPT_ENTRY_SECTORS) * SECTOR_SIZE] = entries
    disk[bak_ent_lba * SECTOR_SIZE : (bak_ent_lba + GPT_ENTRY_SECTORS) * SECTOR_SIZE] = entries
    disk[(total_lbas - 1) * SECTOR_SIZE : total_lbas * SECTOR_SIZE] = make_hdr(total_lbas - 1, 1, bak_ent_lba)

    disk[P1_START * SECTOR_SIZE : (P1_END + 1) * SECTOR_SIZE] = esp_bytes
    disk[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE] = ext4
    if p3_bytes is not None:
        disk[P3_START * SECTOR_SIZE : (P3_END + 1) * SECTOR_SIZE] = p3_bytes

    path.write_bytes(disk)
    return {"ext4_sha256": ext4_sha, "total_lbas": total_lbas, "disk_sha256": hashlib.sha256(disk).hexdigest()}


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
        self.fsinfo_sec = struct.unpack_from("<H", part, 48)[0]
        self.clus_bytes = self.bps * self.spc
        self.fat_off = self.resv * self.bps
        self.data_off = (self.resv + self.nfats * self.fatsz) * self.bps
        tot_sec = struct.unpack_from("<I", part, 32)[0]
        self.total_clusters = (tot_sec - self.resv - self.nfats * self.fatsz) // self.spc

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


def structural_fat32_check(part: bytes, label: str) -> tuple[bool, str]:
    fs = Fat32Reader(part)
    # 1. BPB matches backup boot sector
    if part[:512] != part[6 * fs.bps : 6 * fs.bps + 512]:
        return False, f"{label}: BPB does not match backup boot sector"
    # 2. FAT1 == FAT2
    fbytes = fs.fatsz * fs.bps
    if fs.nfats >= 2:
        f1 = part[fs.fat_off : fs.fat_off + fbytes]
        for fi in range(1, fs.nfats):
            fo = fs.fat_off + fi * fbytes
            if part[fo : fo + fbytes] != f1:
                return False, f"{label}: FAT copy {fi} differs from FAT 0"

    # 3. Walk directory tree checking chains, cross-links, LFN checksums & exact file sizes
    used: dict[int, str] = {}
    visited_dirs: set[int] = set()

    def claim_chain(start_c: int, who: str, expect_min_bytes: int) -> tuple[bool, str, int]:
        if start_c == 0:
            if expect_min_bytes > 0:
                return False, f"{label}: {who} has cluster=0 with size={expect_min_bytes}", 0
            return True, "", 0
        c = start_c
        cnt = 0
        while 2 <= c < 0x0FFFFFF8:
            if c >= fs.total_clusters + 2:
                return False, f"{label}: {who} references out-of-range cluster {c}", 0
            if c in used:
                return False, f"{label}: cross-linked cluster {c} ({who} vs {used[c]})", 0
            used[c] = who
            cnt += 1
            c = fs._next(c)
            if cnt > fs.total_clusters:
                return False, f"{label}: cycle in cluster chain for {who}", 0
        if cnt * fs.clus_bytes < expect_min_bytes:
            return False, f"{label}: truncated chain for {who} ({cnt * fs.clus_bytes} < {expect_min_bytes})", 0
        return True, "", cnt

    def claim_file_chain(start_c: int, who: str, size_bytes: int) -> tuple[bool, str]:
        ok, msg, cnt = claim_chain(start_c, who, size_bytes)
        if not ok:
            return False, msg
        want_clus = (size_bytes + fs.clus_bytes - 1) // fs.clus_bytes if size_bytes > 0 else 0
        if cnt != want_clus:
            return False, f"{label}: cluster count mismatch for {who} (got {cnt}, want {want_clus} for {size_bytes}B)"
        return True, ""

    def walk_dir(dir_c: int, dpath: str) -> tuple[bool, str]:
        if dir_c in visited_dirs:
            return True, ""
        visited_dirs.add(dir_c)
        ok, msg, _ = claim_chain(dir_c, dpath, 0)
        if not ok:
            return False, msg
        raw = fs._read_chain(dir_c)
        lfn_chk: int | None = None
        lfn_seen: list[int] = []
        for off in range(0, len(raw), 32):
            e = raw[off : off + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                lfn_chk = None
                lfn_seen.clear()
                continue
            attr = e[11]
            if attr == 0x0F:
                lfn_seen.append(e[0] & 0x3F)
                if lfn_chk is None:
                    lfn_chk = e[13]
                elif lfn_chk != e[13]:
                    return False, f"{label}: inconsistent LFN checksum in {dpath}"
                continue
            if attr & 0x08:
                lfn_chk = None
                lfn_seen.clear()
                continue
            if lfn_chk is not None:
                if lfn_checksum(e[:11]) != lfn_chk:
                    return False, f"{label}: bad LFN checksum in {dpath}"
                if sorted(lfn_seen) != list(range(1, len(lfn_seen) + 1)):
                    return False, f"{label}: invalid LFN sequence in {dpath}"
            lfn_chk = None
            lfn_seen.clear()
            stem = e[:8].decode("ascii", errors="ignore").rstrip(" ")
            ext = e[8:11].decode("ascii", errors="ignore").rstrip(" ")
            name = f"{stem}.{ext}" if ext else stem
            if name in (".", ".."):
                continue
            clus = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
            size = struct.unpack_from("<I", e, 28)[0]
            child = f"{dpath.rstrip('/')}/{name}"
            if attr & 0x10:
                ok, msg = walk_dir(clus, child)
                if not ok:
                    return False, msg
            else:
                ok, msg = claim_file_chain(clus, child, size)
                if not ok:
                    return False, msg
        return True, ""

    ok, msg = walk_dir(fs.root_clus, "/")
    if not ok:
        return False, msg

    # 4. Verify zero orphan clusters and FSInfo free count matches FAT
    free_actual = 0
    for c in range(2, fs.total_clusters + 2):
        val = fs._next(c)
        if val == 0:
            free_actual += 1
        elif c not in used:
            return False, f"{label}: orphan allocated cluster {c} (FAT={val:#x})"

    if fs.fsinfo_sec > 0 and fs.fsinfo_sec < fs.resv:
        fsi_off = fs.fsinfo_sec * fs.bps
        fsi_free = struct.unpack_from("<I", part, fsi_off + 488)[0]
        if fsi_free != 0xFFFFFFFF and fsi_free != free_actual:
            return False, f"{label}: FSInfo free_clusters mismatch ({fsi_free} != {free_actual})"
        bk_boot = struct.unpack_from("<H", part, 50)[0]
        if bk_boot > 0 and bk_boot + 1 < fs.resv:
            bk_fsi_off = (bk_boot + 1) * fs.bps
            if part[bk_fsi_off : bk_fsi_off + 512] != part[fsi_off : fsi_off + 512]:
                return False, f"{label}: backup FSInfo does not match primary FSInfo"
    return True, "ok"


def find_fsck_fat() -> str | None:
    for cand in (
        shutil.which("fsck.fat"),
        "/opt/homebrew/sbin/fsck.fat",
        "/usr/local/sbin/fsck.fat",
        "/sbin/fsck.fat",
        "/usr/sbin/fsck.fat",
    ):
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return None


def verify_fat32_fsck(part_bytes: bytes, label: str, require_fsck_fat: bool) -> tuple[bool, str]:
    ok, msg = structural_fat32_check(part_bytes, label)
    if not ok:
        return False, msg

    fsck_fat = find_fsck_fat()
    with tempfile.NamedTemporaryFile(suffix=".fat") as f:
        f.write(part_bytes)
        f.flush()
        if fsck_fat:
            r = subprocess.run([fsck_fat, "-n", "-v", f.name], capture_output=True, text=True)
            if r.returncode != 0:
                return False, f"{label}: fsck.fat failed (rc={r.returncode}):\n{r.stdout}\n{r.stderr}"
            print(f"  [OK] {label}: fsck.fat -n -v clean + structural check clean")
            return True, "ok"
        if require_fsck_fat:
            return False, f"{label}: fsck.fat not found (--require-fsck-fat specified)"
        if os.path.isfile("/sbin/fsck_msdos"):
            r = subprocess.run(["/sbin/fsck_msdos", "-n", f.name], capture_output=True, text=True)
            if r.returncode != 0:
                return False, f"{label}: fsck_msdos failed (rc={r.returncode}):\n{r.stdout}\n{r.stderr}"
            print(f"  [OK] {label}: fsck_msdos -n clean + structural FAT32 check clean (fsck.fat runs in CI)")
            return True, "ok"
    return True, "ok"


def _format_rc(rc: int) -> str:
    if rc < 0:
        try:
            return f"{rc} ({signal.Signals(-rc).name})"
        except ValueError:
            pass
    return str(rc)


def run_qemu(ovmf: str, boot_img: Path, target_img: Path, cmds: list[str], timeout: float) -> tuple[str, bool]:
    dbg_fd, dbg_path = tempfile.mkstemp(prefix="olive_inst_dbg_", suffix=".log")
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
        "-d", "cpu_reset,guest_errors",
        "-D", dbg_path,
    ]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
    chunks: list[str] = []
    full = ""
    start = time.monotonic()
    idx = 0
    sent_shutdown_at: float | None = None
    last_send = 0.0
    exited_ok = False
    unexpected_rc: int | None = None
    unexpected_at: float | None = None
    dbg_tail = ""
    try:
        assert proc.stdout is not None and proc.stdin is not None
        fd = proc.stdout.fileno()
        while time.monotonic() - start < timeout:
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                raw = os.read(fd, 65536)
                if not raw:
                    if sent_shutdown_at is None and unexpected_rc is None:
                        try:
                            unexpected_rc = proc.wait(timeout=2.0)
                            unexpected_at = time.monotonic() - start
                        except subprocess.TimeoutExpired:
                            pass
                    break
                chunks.append(raw.decode("utf-8", errors="replace"))
                full = "".join(chunks)
            if proc.poll() is not None:
                if sent_shutdown_at is None and unexpected_rc is None:
                    unexpected_rc = proc.returncode
                    unexpected_at = time.monotonic() - start
                break
            if "[DESKTOP] Olive GUI online" in full and idx < len(cmds):
                gap = 0.9 if idx == 0 else (1.0 if cmds[idx] != "shutdown" else 0.6)
                if idx > 0:
                    prev = cmds[idx - 1]
                    if prev.endswith(" repair") and "[STORTEST-REPAIR]" not in full:
                        continue
                    if prev.endswith(" upgrade") and "[STORTEST-UPGRADE]" not in full:
                        continue
                    if prev.endswith(" killio") and "[STORTEST-KILLIO]" not in full:
                        continue
                    if prev.endswith(" filldisk2") and "[STORTEST-FILLDISK2]" not in full:
                        continue
                    if prev.endswith(" filldisk") and "[STORTEST-FILLDISK]" not in full:
                        continue
                    if prev.startswith("stortest") and not prev.endswith(" repair") and not prev.endswith(" upgrade") and not prev.endswith(" flush") and not prev.endswith(" killio") and not prev.endswith(" filldisk") and not prev.endswith(" filldisk2") and "[STORTEST]" not in full:
                        continue
                    if prev.startswith("storguardtest") and "[STORGUARD]" not in full:
                        continue
                if time.monotonic() - last_send >= gap:
                    c = cmds[idx]
                    proc.stdin.write((c + "\n").encode("ascii"))
                    proc.stdin.flush()
                    if c == "shutdown" or c.endswith(" flush"):
                        sent_shutdown_at = time.monotonic()
                    idx += 1
                    last_send = time.monotonic()
            if sent_shutdown_at is not None and time.monotonic() - sent_shutdown_at > 15.0:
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
        try:
            dbg_text = Path(dbg_path).read_text(encoding="utf-8", errors="replace")
            dbg_tail = "\n".join(dbg_text.splitlines()[-60:])
        except OSError:
            dbg_tail = ""
        try:
            os.unlink(dbg_path)
        except OSError:
            pass
    if not exited_ok:
        if unexpected_rc is not None and unexpected_at is not None:
            print(f"[INSTALLER] QEMU exited unexpectedly with returncode={_format_rc(unexpected_rc)} at {unexpected_at:.2f}s", file=sys.stderr)
        if dbg_tail:
            print("--- QEMU debug log (cpu_reset,guest_errors) tail ---", file=sys.stderr)
            print(dbg_tail, file=sys.stderr)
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
    parser.add_argument("--require-fsck-fat", action="store_true")
    args = parser.parse_args()

    build_dir = Path(args.image).resolve().parent
    with tempfile.TemporaryDirectory(prefix="olive_inst_") as td:
        d = Path(td)

        # ---- Scenario 1: Refuse stortest & storguardtest on non-disposable disk (no sentinel) ----
        print("[INSTALLER TEST] 1/4 Refusal on non-disposable disk (no sentinel)...")
        no_sent = d / "non_disposable.img"
        m1 = create_simulated_linux_disk(no_sent)
        out_r, ok_r = run_qemu(args.ovmf, Path(args.image), no_sent, ["stortest 0", "storguardtest 0", "shutdown"], timeout=90.0)
        if not ok_r:
            return fail("Scenario 1 did not exit cleanly", out_r)
        if "[STORTEST] REFUSED" not in out_r or "[STORGUARD] REFUSED" not in out_r:
            return fail("Scenario 1 did not refuse non-disposable disk", out_r)
        if hashlib.sha256(no_sent.read_bytes()).hexdigest() != m1["disk_sha256"]:
            return fail("Scenario 1 MODIFIED a non-disposable disk!")

        # ---- Scenario 2: Guard refusal checks on dedicated disposable guard image ----
        print("[INSTALLER TEST] 2/4 Guard checks on disposable guard disk...")
        guard_img = d / "guard_disposable.img"
        m2 = create_simulated_linux_disk(guard_img, GUARD_SENTINEL_PATH, GUARD_SENTINEL_BODY)
        out_g, ok_g = run_qemu(args.ovmf, Path(args.image), guard_img, ["storguardtest 0", "shutdown"], timeout=90.0)
        if not ok_g:
            return fail("Scenario 2 did not exit cleanly", out_g)
        if "[STORGUARD] PASS: disposable guard checks refused safely" not in out_g:
            return fail("Scenario 2 guard checks failed", out_g)
        if hashlib.sha256(guard_img.read_bytes()).hexdigest() != m2["disk_sha256"]:
            return fail("Scenario 2 MODIFIED the disposable guard disk!")

        # ---- Scenario 3: Corrupted GPT entry-array CRC rejected without touching disk ----
        print("[INSTALLER TEST] 3/4 Corrupted GPT entry-array CRC rejection...")
        corrupt_img = d / "corrupt_gpt.img"
        m3 = create_simulated_linux_disk(corrupt_img, corrupt_gpt_entries=True)
        out_c, ok_c = run_qemu(args.ovmf, Path(args.image), corrupt_img, ["storguardtest 0 corrupt", "shutdown"], timeout=90.0)
        if not ok_c:
            return fail("Scenario 3 did not exit cleanly", out_c)
        if "[STORGUARD] PASS: corrupted GPT entry-array CRC rejected" not in out_c:
            return fail("Scenario 3 did not reject corrupted GPT entry-array CRC", out_c)
        if hashlib.sha256(corrupt_img.read_bytes()).hexdigest() != m3["disk_sha256"]:
            return fail("Scenario 3 MODIFIED corrupted GPT disk!")

        # ---- Scenario 4: Disposable dual-boot install + 4-core concurrent FAT32 write + fsck ----
        print("[INSTALLER TEST] 4/4 Dual-boot install + 4-core concurrent FAT32 RW + fsck + reboot...")
        target = d / "linux_laptop_disposable.img"
        meta = create_simulated_linux_disk(target, INSTALL_SENTINEL_PATH, INSTALL_SENTINEL_BODY)
        orig_ext4_sha = meta["ext4_sha256"]

        out1, ok1 = run_qemu(args.ovmf, Path(args.image), target, ["partls 0", "stortest 0", "shutdown"], timeout=180.0)
        if not ok1:
            return fail("Boot 1 did not exit cleanly with code 0", out1)
        if "[STORTEST] PASS" not in out1:
            return fail("Boot 1 did not report [STORTEST] PASS", out1)

        disk = target.read_bytes()
        got_ext4_sha = hashlib.sha256(disk[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE]).hexdigest()
        if got_ext4_sha != orig_ext4_sha:
            return fail(f"LINUX EXT4 PARTITION WAS MODIFIED! {got_ext4_sha} != {orig_ext4_sha}")

        gok, gmsg, parts = parse_gpt(disk)
        if not gok or len(parts) != 3:
            return fail(f"GPT validation failed: {gmsg} parts={len(parts)}")

        p1 = parts[0]
        p3 = parts[2]
        p1_bytes = disk[int(p1["first"]) * SECTOR_SIZE : (int(p1["last"]) + 1) * SECTOR_SIZE]
        p3_bytes = disk[int(p3["first"]) * SECTOR_SIZE : (int(p3["last"]) + 1) * SECTOR_SIZE]

        esp = Fat32Reader(p1_bytes)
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

        p3_fs = Fat32Reader(p3_bytes)
        if p3_fs.read_file("/OLIVEOS.TAG") is None:
            return fail("p3 missing /OLIVEOS.TAG")
        if p3_fs.read_file("/OliveNotes/PersistCheck.txt") != b"PERSISTENT_OLIVE_DATA_OK\n":
            return fail("p3 PersistCheck.txt mismatch")

        # Verify all 20 concurrent multi-cluster files & 8 shared-dir files byte-for-byte
        for w in range(4):
            for i in range(5):
                fp = f"/MT_W{w}/Data_{w}_{i}.bin"
                total = 3072 + 512 * i
                want = bytes(((w * 53 + i * 17 + k * 7) & 0xFF) for k in range(total))
                got = p3_fs.read_file(fp)
                if got != want:
                    return fail(f"Concurrent file {fp} mismatch (got {None if got is None else len(got)}B, want {total}B)")
            for i in range(2):
                sp = f"/MT_SHARED/W{w}_{i}.txt"
                want = f"MT_OK_{w}_{i}\n".encode("ascii")
                got = p3_fs.read_file(sp)
                if got != want:
                    return fail(f"Shared-dir file {sp} mismatch: {got!r} != {want!r}")

        # Verify FAT32 consistency on BOTH p1 (ESP) and p3 (OLIVE-DATA)
        ok_f1, msg_f1 = verify_fat32_fsck(p1_bytes, "p1-ESP", args.require_fsck_fat)
        if not ok_f1:
            return fail(msg_f1)
        ok_f3, msg_f3 = verify_fat32_fsck(p3_bytes, "p3-OLIVE-DATA", args.require_fsck_fat)
        if not ok_f3:
            return fail(msg_f3)

        # Boot 2: persistence across reboot
        out2, ok2 = run_qemu(
            args.ovmf, Path(args.image), target,
            ["cat /mnt/olive/OliveNotes/PersistCheck.txt", "ls /mnt/olive/MT_W3", "shutdown"],
            timeout=90.0,
        )
        if not ok2:
            return fail("Boot 2 did not exit cleanly with code 0", out2)
        if "PERSISTENT_OLIVE_DATA_OK" not in out2 or "Data_3_4.bin" not in out2:
            return fail("Boot 2 failed to read persisted concurrent files from /mnt/olive", out2)

        core_map = (
            ("EFI/OLIVE/BOOTX64.EFI", "BOOTX64.EFI"),
            ("EFI/OLIVE/KERNEL.ELF", "kernel.elf"),
            ("EFI/OLIVE/INIT.ELF", "init.elf"),
            ("EFI/OLIVE/SHELL.ELF", "shell.elf"),
            ("EFI/OLIVE/RAMFS.ELF", "ramfs.elf"),
            ("EFI/OLIVE/DESKTOP.ELF", "desktop.elf"),
            ("EFI/OLIVE/APPS.ELF", "apps.elf"),
            ("EFI/OLIVE/NETD.ELF", "netd.elf"),
        )
        user_note_body = b"DO_NOT_ERASE_USER_NOTES\n"

        def verify_repaired_or_upgraded(img_path: Path, orig_sha: str, expect_data: bool, tag: str) -> tuple[bool, str]:
            raw = img_path.read_bytes()
            got_sha = hashlib.sha256(raw[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE]).hexdigest()
            if got_sha != orig_sha:
                return False, f"{tag}: LINUX EXT4 PARTITION WAS MODIFIED!"
            gok2, gmsg2, prts = parse_gpt(raw)
            want_parts = 3 if expect_data else 2
            if not gok2 or len(prts) != want_parts:
                return False, f"{tag}: GPT validation failed: {gmsg2} parts={len(prts)} (want {want_parts})"
            ep1 = raw[int(prts[0]["first"]) * SECTOR_SIZE : (int(prts[0]["last"]) + 1) * SECTOR_SIZE]
            efs = Fat32Reader(ep1)
            if efs.read_file("/EFI/ubuntu/grubx64.efi") != UBUNTU_GRUB_CANARY:
                return False, f"{tag}: Ubuntu grubx64.efi modified!"
            if efs.read_file("/EFI/BOOT/BOOTX64.EFI") != FALLBACK_BOOTX64_CANARY:
                return False, f"{tag}: Non-Olive fallback BOOTX64.EFI overwritten!"
            if efs.read_file("/loader/entries/linux.conf") != LINUX_CONF_CANARY:
                return False, f"{tag}: Linux systemd-boot entry modified!"
            for fat_p, host_name in list(core_map) + [("EFI/OLIVE/BUILDID.TXT", "BUILDID.TXT")]:
                want = (build_dir / host_name).read_bytes()
                got = efs.read_file("/" + fat_p)
                if got != want:
                    return False, f"{tag}: /{fat_p} mismatch (got {None if got is None else len(got)}B, want {len(want)}B)"
            oc = efs.read_file("/loader/entries/olive-os.conf")
            if oc is None or b"/EFI/OLIVE/BOOTX64.EFI" not in oc:
                return False, f"{tag}: olive-os.conf missing or invalid"
            ok_e, msg_e = verify_fat32_fsck(ep1, f"{tag}-p1-ESP", args.require_fsck_fat)
            if not ok_e:
                return False, msg_e
            if expect_data:
                ep3 = raw[int(prts[2]["first"]) * SECTOR_SIZE : (int(prts[2]["last"]) + 1) * SECTOR_SIZE]
                dfs = Fat32Reader(ep3)
                if dfs.read_file("/OLIVEOS.TAG") is None:
                    return False, f"{tag}: p3 missing /OLIVEOS.TAG"
                if dfs.read_file("/UserNotes/keep.txt") != user_note_body:
                    return False, f"{tag}: p3 /UserNotes/keep.txt was lost or modified!"
                ok_d, msg_d = verify_fat32_fsck(ep3, f"{tag}-p3-OLIVE-DATA", args.require_fsck_fat)
                if not ok_d:
                    return False, msg_d
            return True, "ok"

        # ---- Scenario 5a: Corrupt/partial Olive install repair (ESP-only mode) ----
        print("[INSTALLER TEST] 5/6 Corrupted/partial install repair (ESP-only & Dual-Boot+Data)...")
        corrupt_esp_files = {
            "EFI/OLIVE/BOOTX64.EFI": (build_dir / "BOOTX64.EFI").read_bytes(),
            "EFI/OLIVE/KERNEL.ELF": b"BAD!" + b"\x00" * 508,
            # INIT.ELF intentionally missing
            "EFI/OLIVE/BUILDID.TXT": b"",
            "loader/entries/olive-os.conf": b"",
        }
        rep_esp = d / "repair_esp_only.img"
        m5a = create_simulated_linux_disk(
            rep_esp, INSTALL_SENTINEL_PATH, INSTALL_SENTINEL_BODY, esp_extra_files=corrupt_esp_files
        )
        out5a, ok5a = run_qemu(args.ovmf, Path(args.image), rep_esp, ["stortest 0 repair", "shutdown"], timeout=150.0)
        if not ok5a or "[STORTEST-REPAIR] PASS" not in out5a:
            return fail("Scenario 5a (ESP-only repair) failed", out5a)
        vok, vmsg = verify_repaired_or_upgraded(rep_esp, str(m5a["ext4_sha256"]), False, "repair-esp")
        if not vok:
            return fail(vmsg)

        # ---- Scenario 5b: Corrupt/partial Olive install repair (Dual-Boot+Data, missing OLIVEOS.TAG) ----
        rep_dual = d / "repair_dual.img"
        m5b = create_simulated_linux_disk(
            rep_dual,
            INSTALL_SENTINEL_PATH,
            INSTALL_SENTINEL_BODY,
            esp_extra_files=corrupt_esp_files,
            data_files={"UserNotes/keep.txt": user_note_body},  # /OLIVEOS.TAG intentionally missing
        )
        out5b, ok5b = run_qemu(args.ovmf, Path(args.image), rep_dual, ["stortest 0 repair", "shutdown"], timeout=150.0)
        if not ok5b or "[STORTEST-REPAIR] PASS" not in out5b:
            return fail("Scenario 5b (Dual-Boot repair) failed", out5b)
        vok, vmsg = verify_repaired_or_upgraded(rep_dual, str(m5b["ext4_sha256"]), True, "repair-dual")
        if not vok:
            return fail(vmsg)

        # ---- Scenario 6: Older Olive image detection & upgrade (preserving user data) ----
        print("[INSTALLER TEST] 6/6 Older image detection & upgrade...")
        old_esp_files = {fat_p: (build_dir / host_name).read_bytes() for fat_p, host_name in core_map}
        old_esp_files["EFI/OLIVE/BUILDID.TXT"] = b"commit=000000000000\n"
        upg_img = d / "upgrade_dual.img"
        m6 = create_simulated_linux_disk(
            upg_img,
            INSTALL_SENTINEL_PATH,
            INSTALL_SENTINEL_BODY,
            esp_extra_files=old_esp_files,
            data_files={"OLIVEOS.TAG": b"OLIVE_OS_DATA_PARTITION\n", "UserNotes/keep.txt": user_note_body},
        )
        out6, ok6 = run_qemu(args.ovmf, Path(args.image), upg_img, ["stortest 0 upgrade", "shutdown"], timeout=150.0)
        if not ok6 or "[STORTEST-UPGRADE] PASS" not in out6:
            return fail("Scenario 6 (upgrade) failed", out6)
        vok, vmsg = verify_repaired_or_upgraded(upg_img, str(m6["ext4_sha256"]), True, "upgrade-dual")
        if not vok:
            return fail(vmsg)

        # ---- Scenario 7: Write unsynced data + immediate kernel poweroff flush + verify ----
        print("[INSTALLER TEST] 7/7 Write unsynced data, immediate poweroff flush, FSInfo/fsck & reboot...")
        flush_img = d / "flush_poweroff.img"
        m7 = create_simulated_linux_disk(
            flush_img,
            INSTALL_SENTINEL_PATH,
            INSTALL_SENTINEL_BODY,
            data_files={"OLIVEOS.TAG": b"OLIVE_OS_DATA_PARTITION\n"},
        )
        out7, ok7 = run_qemu(args.ovmf, Path(args.image), flush_img, ["stortest 0 flush"], timeout=120.0)
        if not ok7:
            return fail("Scenario 7 (flush poweroff) did not exit cleanly with code 0", out7)
        if "[STORTEST-FLUSH] WROTE_UNSYNCED_POWEROFF_NOW" not in out7:
            return fail("Scenario 7 did not write unsynced data and trigger immediate poweroff", out7)
        post_flush = out7.split("[STORTEST-FLUSH] WROTE_UNSYNCED_POWEROFF_NOW", 1)[1]
        if "[PWR] Flushed " not in post_flush or "dirty)" not in post_flush or "drive cache(s) before poweroff" not in post_flush:
            return fail("Scenario 7 missing kernel poweroff flush summary line", out7)
        if "[PWR] ERROR:" in post_flush or "[PWR] WARNING:" in post_flush:
            return fail("Scenario 7 reported unexpected poweroff flush errors/warnings", out7)

        raw7 = flush_img.read_bytes()
        got_ext4_7 = hashlib.sha256(raw7[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE]).hexdigest()
        if got_ext4_7 != str(m7["ext4_sha256"]):
            return fail("Scenario 7: LINUX EXT4 PARTITION WAS MODIFIED!")
        gok7, gmsg7, parts7 = parse_gpt(raw7)
        if not gok7 or len(parts7) != 3:
            return fail(f"Scenario 7: GPT validation failed: {gmsg7} parts={len(parts7)}")
        p3_7 = raw7[int(parts7[2]["first"]) * SECTOR_SIZE : (int(parts7[2]["last"]) + 1) * SECTOR_SIZE]
        fs7 = Fat32Reader(p3_7)
        if fs7.read_file("/FlushTest/Marker.txt") != b"POWEROFF_FLUSH_PERSIST_OK\n":
            return fail("Scenario 7: /FlushTest/Marker.txt missing or mismatched after immediate poweroff")
        want_bin = bytes(((i * 37 + 11) & 0xFF) for i in range(20480))
        got_bin = fs7.read_file("/FlushTest/ImmediatePoweroff.bin")
        if got_bin != want_bin:
            return fail(f"Scenario 7: /FlushTest/ImmediatePoweroff.bin mismatch (got {None if got_bin is None else len(got_bin)}B, want {len(want_bin)}B)")
        ok_f7, msg_f7 = verify_fat32_fsck(p3_7, "flush-p3-OLIVE-DATA", args.require_fsck_fat)
        if not ok_f7:
            return fail(msg_f7)

        out7b, ok7b = run_qemu(
            args.ovmf, Path(args.image), flush_img,
            ["cat /mnt/olive/FlushTest/Marker.txt", "ls /mnt/olive/FlushTest", "shutdown"],
            timeout=90.0,
        )
        if not ok7b:
            return fail("Scenario 7 Boot 2 did not exit cleanly with code 0", out7b)
        if "POWEROFF_FLUSH_PERSIST_OK" not in out7b or "ImmediatePoweroff.bin" not in out7b:
            return fail("Scenario 7 Boot 2 failed to read flushed files from /mnt/olive", out7b)

        # ---- Scenario 8: Kill processes during concurrent file I/O + rescan + fsck ----
        print("[INSTALLER TEST] 8/8 Kill processes during concurrent file I/O + rescan + fsck...")
        killio_img = d / "killio_rescan.img"
        m8 = create_simulated_linux_disk(
            killio_img,
            INSTALL_SENTINEL_PATH,
            INSTALL_SENTINEL_BODY,
            data_files={"OLIVEOS.TAG": b"OLIVE_OS_DATA_PARTITION\n"},
        )
        out8, ok8 = run_qemu(args.ovmf, Path(args.image), killio_img, ["stortest 0 killio", "shutdown"], timeout=150.0)
        if not ok8:
            return fail("Scenario 8 (killio rescan) did not exit cleanly with code 0", out8)
        if "[STORTEST-KILLIO] PASS" not in out8:
            return fail("Scenario 8 (killio rescan) did not report PASS", out8)
        raw8 = killio_img.read_bytes()
        got_ext4_8 = hashlib.sha256(raw8[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE]).hexdigest()
        if got_ext4_8 != str(m8["ext4_sha256"]):
            return fail("Scenario 8: LINUX EXT4 PARTITION WAS MODIFIED!")
        gok8, gmsg8, parts8 = parse_gpt(raw8)
        if not gok8 or len(parts8) != 3:
            return fail(f"Scenario 8: GPT validation failed: {gmsg8} parts={len(parts8)}")
        p3_8 = raw8[int(parts8[2]["first"]) * SECTOR_SIZE : (int(parts8[2]["last"]) + 1) * SECTOR_SIZE]
        fs8 = Fat32Reader(p3_8)
        if fs8.read_file("/KillIo/PostRescan.txt") != b"KILLIO_RESCAN_OK\n":
            return fail("Scenario 8: /KillIo/PostRescan.txt missing or mismatched after kill+rescan")
        ok_f8, msg_f8 = verify_fat32_fsck(p3_8, "killio-p3-OLIVE-DATA", args.require_fsck_fat)
        if not ok_f8:
            return fail(msg_f8)

        # ---- Scenario 9: Fill-the-disk FAT32 out-of-space rollback + fsck.fat ----
        print("[INSTALLER TEST] 9/9 Fill-the-disk FAT32 out-of-space rollback (new, append, overwrite, mkdir) + fsck...")
        fill_img = d / "filldisk.img"
        m9 = create_simulated_linux_disk(
            fill_img,
            INSTALL_SENTINEL_PATH,
            INSTALL_SENTINEL_BODY,
            data_files={"OLIVEOS.TAG": b"OLIVE_OS_DATA_PARTITION\n"},
            data_leave_free_clusters=20,
        )
        out9a, ok9a = run_qemu(args.ovmf, Path(args.image), fill_img, ["stortest 0 filldisk", "shutdown"], timeout=150.0)
        if not ok9a or "[STORTEST-FILLDISK] PASS" not in out9a:
            return fail("Scenario 9a (filldisk) failed", out9a)
        raw9a = fill_img.read_bytes()
        if hashlib.sha256(raw9a[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE]).hexdigest() != str(m9["ext4_sha256"]):
            return fail("Scenario 9a: LINUX EXT4 PARTITION WAS MODIFIED!")
        gok9a, gmsg9a, parts9a = parse_gpt(raw9a)
        if not gok9a or len(parts9a) != 3:
            return fail(f"Scenario 9a: GPT validation failed: {gmsg9a} parts={len(parts9a)}")
        p3_9a = raw9a[int(parts9a[2]["first"]) * SECTOR_SIZE : (int(parts9a[2]["last"]) + 1) * SECTOR_SIZE]
        fs9a = Fat32Reader(p3_9a)
        if fs9a.read_file("/FillDir/AppendTarget.bin") != bytes([0xA1]) * 1500:
            return fail("Scenario 9a: AppendTarget.bin corrupted")
        if fs9a.read_file("/FillDir/EmptyTarget.bin") != b"":
            return fail("Scenario 9a: EmptyTarget.bin corrupted")
        if fs9a.read_file("/FillDir/OverwriteTarget.bin") != bytes([0xC3]) * 1000:
            return fail("Scenario 9a: OverwriteTarget.bin mismatch after shrink")
        if fs9a.read_file("/FillDir/AFTER/OK.TXT") != bytes([0xD4]) * 512:
            return fail("Scenario 9a: AFTER/OK.TXT mismatch")
        for bad_path in (
            "/FillDir/TooBigNewFile.bin",
            "/FillDir/NoSpaceFile.bin",
            "/FillDir/FullSubDir/NeedGrow.bin",
            "/FillDir/FullSubDir/NeedsTwoClusters",
            "/FillDir/NoSpaceDir",
            "/FillDir/AFTER/FullAgain",
        ):
            comps = [c.lower() for c in bad_path.strip("/").split("/")]
            cur = fs9a.root_clus
            exists = True
            for ci, comp in enumerate(comps):
                ents = fs9a._list(cur)
                if comp not in ents:
                    exists = False
                    break
                is_dir, clus, _ = ents[comp]
                if ci + 1 < len(comps):
                    if not is_dir:
                        exists = False
                        break
                    cur = clus
            if exists:
                return fail(f"Scenario 9a: failed entry should not exist: {bad_path}")
        fsi9a = struct.unpack_from("<I", p3_9a, fs9a.fsinfo_sec * fs9a.bps + 488)[0]
        if fsi9a != 0:
            return fail(f"Scenario 9a: expected FSInfo free_clusters == 0, got {fsi9a}")
        ok_f9a, msg_f9a = verify_fat32_fsck(p3_9a, "filldisk-0free-p3", args.require_fsck_fat)
        if not ok_f9a:
            return fail(msg_f9a)

        out9b, ok9b = run_qemu(args.ovmf, Path(args.image), fill_img, ["stortest 0 filldisk2", "shutdown"], timeout=150.0)
        if not ok9b or "[STORTEST-FILLDISK2] PASS" not in out9b:
            return fail("Scenario 9b (filldisk2) failed", out9b)
        raw9b = fill_img.read_bytes()
        if hashlib.sha256(raw9b[P2_START * SECTOR_SIZE : (P2_END + 1) * SECTOR_SIZE]).hexdigest() != str(m9["ext4_sha256"]):
            return fail("Scenario 9b: LINUX EXT4 PARTITION WAS MODIFIED!")
        gok9b, gmsg9b, parts9b = parse_gpt(raw9b)
        if not gok9b or len(parts9b) != 3:
            return fail(f"Scenario 9b: GPT validation failed: {gmsg9b} parts={len(parts9b)}")
        p3_9b = raw9b[int(parts9b[2]["first"]) * SECTOR_SIZE : (int(parts9b[2]["last"]) + 1) * SECTOR_SIZE]
        fs9b = Fat32Reader(p3_9b)
        if fs9b.read_file("/FillDir/AppendTarget.bin") != bytes([0xA1]) * 1500:
            return fail("Scenario 9b: AppendTarget.bin corrupted")
        if fs9b.read_file("/FillDir/OverwriteTarget.bin") != bytes([0xC3]) * 1000:
            return fail("Scenario 9b: OverwriteTarget.bin corrupted")
        fsi9b = struct.unpack_from("<I", p3_9b, fs9b.fsinfo_sec * fs9b.bps + 488)[0]
        if fsi9b != 10:
            return fail(f"Scenario 9b: expected FSInfo free_clusters == 10, got {fsi9b}")
        ok_f9b, msg_f9b = verify_fat32_fsck(p3_9b, "filldisk-10free-p3", args.require_fsck_fat)
        if not ok_f9b:
            return fail(msg_f9b)

    print("[INSTALLER TEST] PASS: all 9 scenarios verified (refusal, guards, corrupt GPT CRC, 4-core concurrent RW + fsck + reboot, repair, upgrade, immediate poweroff flush, kill during I/O + rescan, fill-the-disk rollback + fsck)!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
