#!/usr/bin/env python3
"""Build a GPT-partitioned FAT32 EFI System Partition image (zero external deps).

Produces a bootable disk image usable both in QEMU+OVMF and when written directly
to a USB flash drive (e.g. `dd if=build/olive-esp.img of=/dev/diskX bs=4m`) for
booting on pure-UEFI x86_64 hardware such as an Intel N150 laptop.
"""

from __future__ import annotations

import argparse
import os
import struct
import sys
import uuid
import zlib

SECTOR_SIZE = 512
DEFAULT_SIZE_MIB = 64
ESP_START_LBA = 2048  # 1 MiB aligned
GPT_ENTRY_COUNT = 128
GPT_ENTRY_SIZE = 128
GPT_ENTRY_SECTORS = (GPT_ENTRY_COUNT * GPT_ENTRY_SIZE) // SECTOR_SIZE  # 32

EFI_SYSTEM_GUID = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")


def guid_bytes(u: uuid.UUID) -> bytes:
    return u.bytes_le


def make_short_name(name: str) -> bytes:
    """Convert an 8.3 ASCII filename to 11-byte FAT directory entry name."""
    if name in (".", ".."):
        return name.encode("ascii").ljust(11, b" ")
    upper = name.upper()
    if "." in upper:
        stem, ext = upper.rsplit(".", 1)
    else:
        stem, ext = upper, ""
    if not (1 <= len(stem) <= 8) or len(ext) > 3:
        raise ValueError(f"Non-8.3 FAT filename not supported: {name!r}")
    return stem.encode("ascii").ljust(8, b" ") + ext.encode("ascii").ljust(3, b" ")


def make_dir_entry(short_name: bytes, attr: int, first_cluster: int, size: int) -> bytes:
    return struct.pack(
        "<11sBBBHHHHHHHL",
        short_name,
        attr,
        0,  # ntres
        0,  # crt_time_tenth
        0,  # crt_time
        0,  # crt_date
        0,  # acc_date
        (first_cluster >> 16) & 0xFFFF,
        0,  # wrt_time
        0,  # wrt_date
        first_cluster & 0xFFFF,
        size,
    )


class Fat32Builder:
    def __init__(self, total_sectors: int, volume_label: str = "OLIVEOS") -> None:
        self.total_sectors = total_sectors
        self.reserved_sectors = 32
        self.num_fats = 2
        self.sectors_per_cluster = 1
        self.bytes_per_cluster = SECTOR_SIZE * self.sectors_per_cluster
        self.root_cluster = 2

        # Solve FAT size iteratively so data area >= 65525 clusters (FAT32 spec).
        fat_sz = 1
        while True:
            data_sectors = total_sectors - self.reserved_sectors - self.num_fats * fat_sz
            clusters = data_sectors // self.sectors_per_cluster
            needed = ((clusters + 2) * 4 + SECTOR_SIZE - 1) // SECTOR_SIZE
            if needed <= fat_sz:
                break
            fat_sz = needed
        if clusters < 65525:
            raise ValueError(
                f"FAT32 requires >= 65525 clusters, got {clusters}; increase image size"
            )

        self.fat_sz = fat_sz
        self.data_start_sector = self.reserved_sectors + self.num_fats * self.fat_sz
        self.total_clusters = clusters
        self.volume_label = volume_label.upper().ljust(11, " ")[:11].encode("ascii")

        # FAT entries (index 0, 1 reserved; cluster 2 is root dir).
        self.fat = [0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF]
        self.clusters: dict[int, bytearray] = {2: bytearray(self.bytes_per_cluster)}
        self.dir_entries: dict[int, list[bytes]] = {2: []}

        # Add volume label entry in root directory.
        self.dir_entries[2].append(
            make_dir_entry(self.volume_label, 0x08, 0, 0)
        )

    def _alloc_cluster(self) -> int:
        c = len(self.fat)
        if c >= self.total_clusters + 2:
            raise RuntimeError("FAT32 image out of space")
        self.fat.append(0x0FFFFFFF)
        self.clusters[c] = bytearray(self.bytes_per_cluster)
        return c

    def _ensure_dir(self, path_parts: list[str]) -> int:
        cur = self.root_cluster
        for part in path_parts:
            short = make_short_name(part)
            found = None
            for ent in self.dir_entries[cur]:
                if ent[:11] == short and (ent[11] & 0x10):
                    hi = struct.unpack_from("<H", ent, 20)[0]
                    lo = struct.unpack_from("<H", ent, 26)[0]
                    found = (hi << 16) | lo
                    break
            if found is None:
                found = self._alloc_cluster()
                self.dir_entries[found] = [
                    make_dir_entry(make_short_name("."), 0x10, found, 0),
                    make_dir_entry(make_short_name(".."), 0x10, 0 if cur == 2 else cur, 0),
                ]
                self.dir_entries[cur].append(make_dir_entry(short, 0x10, found, 0))
            cur = found
        return cur

    def add_file(self, fat_path: str, data: bytes) -> None:
        parts = [p for p in fat_path.strip("/").split("/") if p]
        if not parts:
            raise ValueError(f"Invalid FAT path: {fat_path!r}")
        parent = self._ensure_dir(parts[:-1])
        fname = make_short_name(parts[-1])

        if len(data) == 0:
            first_cluster = 0
        else:
            n_clusters = (len(data) + self.bytes_per_cluster - 1) // self.bytes_per_cluster
            first_cluster = 0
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

        self.dir_entries[parent].append(make_dir_entry(fname, 0x20, first_cluster, len(data)))

    def _pack_directories(self) -> None:
        max_entries_per_cluster = self.bytes_per_cluster // 32
        for start_cluster, entries in list(self.dir_entries.items()):
            cur = start_cluster
            idx = 0
            while idx < len(entries):
                buf = self.clusters[cur]
                slot = 0
                while slot < max_entries_per_cluster and idx < len(entries):
                    off = slot * 32
                    buf[off : off + 32] = entries[idx]
                    slot += 1
                    idx += 1
                if idx < len(entries):
                    nxt = self._alloc_cluster()
                    self.fat[cur] = nxt
                    cur = nxt

    def build(self) -> bytearray:
        self._pack_directories()
        img = bytearray(self.total_sectors * SECTOR_SIZE)

        # Boot sector (BPB + FAT32 EBPB)
        bs = bytearray(SECTOR_SIZE)
        bs[0:3] = b"\xEB\x58\x90"
        bs[3:11] = b"OLIVEFAT"
        struct.pack_into(
            "<HBHBHHBHHHII",
            bs,
            11,
            SECTOR_SIZE,
            self.sectors_per_cluster,
            self.reserved_sectors,
            self.num_fats,
            0,  # root_ent_cnt (0 for FAT32)
            0,  # tot_sec_16
            0xF8,  # media
            0,  # fat_sz_16
            63,  # sec_per_trk
            255,  # num_heads
            ESP_START_LBA,  # hidden sectors
            self.total_sectors,
        )
        struct.pack_into(
            "<IHHIHH12sBBBI11s8s",
            bs,
            36,
            self.fat_sz,
            0,  # ext_flags
            0,  # fs_ver
            self.root_cluster,
            1,  # fs_info
            6,  # bk_boot_sec
            b"\x00" * 12,
            0x80,  # drv_num
            0,
            0x29,  # boot_sig
            0x0117E001,  # vol_id (deterministic)
            self.volume_label,
            b"FAT32   ",
        )
        bs[510:512] = b"\x55\xAA"

        img[0:SECTOR_SIZE] = bs
        img[6 * SECTOR_SIZE : 7 * SECTOR_SIZE] = bs

        # FSInfo sector (sector 1 and backup at sector 7)
        fsi = bytearray(SECTOR_SIZE)
        struct.pack_into("<I", fsi, 0, 0x41615252)
        struct.pack_into("<I", fsi, 484, 0x61417272)
        free_clusters = self.total_clusters - (len(self.fat) - 2)
        struct.pack_into("<II", fsi, 488, free_clusters, len(self.fat))
        struct.pack_into("<I", fsi, 508, 0xAA550000)
        img[1 * SECTOR_SIZE : 2 * SECTOR_SIZE] = fsi
        img[7 * SECTOR_SIZE : 8 * SECTOR_SIZE] = fsi

        # Write FAT copies
        fat_bytes = bytearray(self.fat_sz * SECTOR_SIZE)
        for i, val in enumerate(self.fat):
            struct.pack_into("<I", fat_bytes, i * 4, val & 0x0FFFFFFF)
        for copy in range(self.num_fats):
            off = (self.reserved_sectors + copy * self.fat_sz) * SECTOR_SIZE
            img[off : off + len(fat_bytes)] = fat_bytes

        # Write allocated clusters
        for c, buf in self.clusters.items():
            sector = self.data_start_sector + (c - 2) * self.sectors_per_cluster
            off = sector * SECTOR_SIZE
            img[off : off + self.bytes_per_cluster] = buf

        return img


def build_gpt_image(
    files: list[tuple[str, str]], output_path: str, size_mib: int
) -> None:
    total_lbas = (size_mib * 1024 * 1024) // SECTOR_SIZE
    first_usable = 2 + GPT_ENTRY_SECTORS  # 34
    last_usable = total_lbas - 2 - GPT_ENTRY_SECTORS  # total_lbas - 34
    esp_end_lba = last_usable
    esp_sectors = esp_end_lba - ESP_START_LBA + 1

    fat = Fat32Builder(esp_sectors, volume_label="OLIVE")
    for fat_path, host_path in files:
        with open(host_path, "rb") as f:
            data = f.read()
        fat.add_file(fat_path, data)
    esp_data = fat.build()

    disk = bytearray(total_lbas * SECTOR_SIZE)

    # LBA 0: Protective MBR
    mbr = bytearray(SECTOR_SIZE)
    struct.pack_into(
        "<BBBBBBBBII",
        mbr,
        446,
        0x00,
        0x00, 0x02, 0x00,  # CHS start
        0xEE,              # GPT protective partition
        0xFF, 0xFF, 0xFF,  # CHS end
        1,
        min(total_lbas - 1, 0xFFFFFFFF),
    )
    mbr[510:512] = b"\x55\xAA"
    disk[0:SECTOR_SIZE] = mbr

    # Deterministic GUIDs so repeated builds produce identical images
    disk_guid = uuid.UUID("A17E0001-0117-4000-8000-000000000001")
    esp_part_guid = uuid.UUID("A17E0001-0117-4000-8000-000000000002")

    # GPT Partition Entry Array
    entries = bytearray(GPT_ENTRY_COUNT * GPT_ENTRY_SIZE)
    part_name = "OLIVE ESP".encode("utf-16le").ljust(72, b"\x00")
    struct.pack_into(
        "<16s16sQQQ72s",
        entries,
        0,
        guid_bytes(EFI_SYSTEM_GUID),
        guid_bytes(esp_part_guid),
        ESP_START_LBA,
        esp_end_lba,
        0,  # attributes
        part_name,
    )
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    def make_gpt_header(current_lba: int, backup_lba: int, entry_lba: int) -> bytes:
        hdr = bytearray(SECTOR_SIZE)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII",
            hdr,
            0,
            b"EFI PART",
            0x00010000,  # revision 1.0
            92,          # header size
            0,           # header CRC32 placeholder
            0,           # reserved
            current_lba,
            backup_lba,
            first_usable,
            last_usable,
            guid_bytes(disk_guid),
            entry_lba,
            GPT_ENTRY_COUNT,
            GPT_ENTRY_SIZE,
            entries_crc,
        )
        crc = zlib.crc32(hdr[:92]) & 0xFFFFFFFF
        struct.pack_into("<I", hdr, 16, crc)
        return bytes(hdr)

    primary_hdr = make_gpt_header(1, total_lbas - 1, 2)
    backup_entry_lba = total_lbas - 1 - GPT_ENTRY_SECTORS
    backup_hdr = make_gpt_header(total_lbas - 1, 1, backup_entry_lba)

    disk[1 * SECTOR_SIZE : 2 * SECTOR_SIZE] = primary_hdr
    disk[2 * SECTOR_SIZE : (2 + GPT_ENTRY_SECTORS) * SECTOR_SIZE] = entries
    disk[backup_entry_lba * SECTOR_SIZE : (backup_entry_lba + GPT_ENTRY_SECTORS) * SECTOR_SIZE] = entries
    disk[(total_lbas - 1) * SECTOR_SIZE : total_lbas * SECTOR_SIZE] = backup_hdr

    # Copy ESP FAT32 volume
    esp_off = ESP_START_LBA * SECTOR_SIZE
    disk[esp_off : esp_off + len(esp_data)] = esp_data

    os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
    with open(output_path, "wb") as f:
        f.write(disk)
    print(f"Wrote GPT FAT32 ESP image: {output_path} ({size_mib} MiB, {len(files)} files)")


def main() -> int:
    parser = argparse.ArgumentParser(description="Create GPT FAT32 EFI disk image for Olive")
    parser.add_argument("-o", "--output", required=True, help="Output image path")
    parser.add_argument("--size-mib", type=int, default=DEFAULT_SIZE_MIB, help="Image size in MiB")
    parser.add_argument(
        "files",
        nargs="+",
        help="Files to include as FAT_PATH=HOST_PATH (e.g. EFI/BOOT/BOOTX64.EFI=build/BOOTX64.EFI)",
    )
    args = parser.parse_args()

    mappings: list[tuple[str, str]] = []
    for item in args.files:
        if "=" not in item:
            print(f"Error: expected FAT_PATH=HOST_PATH, got {item!r}", file=sys.stderr)
            return 1
        fat_path, host_path = item.split("=", 1)
        mappings.append((fat_path, host_path))

    build_gpt_image(mappings, args.output, args.size_mib)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
