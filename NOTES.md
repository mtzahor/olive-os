# Olive OS — Persistent Boot Logging (Intel N150 & Mac)

Olive OS mirrors `klog` continuously into a reserved 64 KiB RAM region at `0x08000000` (verified to survive warm reset on the Intel N150). On the next warm boot, the UEFI bootloader validates that region before any allocations and saves it to `\LOG.TXT` (rotating the prior one to `\LOG.OLD`) **only on the volume it booted from**. Boot-log saving remains UEFI-only; kernel persistent storage writes are capability-gated (`CAP_SYSINFO` + `RIGHT_WRITE`) and enforce hard Linux/ESP protection guards.

## Laptop Test Steps

1. Write `build/olive-esp.img` to your USB stick (or replace `\EFI\BOOT\BOOTX64.EFI` and `\EFI\OLIVE\*.ELF` on your existing Olive USB stick).
2. Boot the N150 laptop from USB.
3. To capture a log manually:
   - Run `savelog` in Terminal (triggers a clean warm reset via `0xCF9 = 0x06`).
   - On the next boot, Terminal shows `PERSISTENT BOOT LOG: SAVED \LOG.TXT (...)` and Desktop shows a toast.
   - Run `bootlog` anytime to inspect the current mirror, previous save status, and watchdog state.
4. Automatic captures:
   - **Kernel panic**: prints `[PANIC]`, flushes the RAM log, and warm-resets automatically.
   - **System hang**: a 30-second heartbeat watchdog prints `[WATCHDOG]`, flushes the RAM log, and warm-resets automatically.
5. Reading the logs on your Mac:
   - **Normal FAT32 USB stick**: macOS auto-mounts it at `/Volumes/<NAME>/LOG.TXT` (and `LOG.OLD`).
   - **Direct `olive-esp.img` flash (GPT EFI System Partition)**: run `diskutil list` to find the USB partition (e.g. `disk4s1`), then `diskutil mount disk4s1` to mount it under `/Volumes/OLIVE/LOG.TXT`.
   - Attach or share `LOG.TXT` (or `LOG.OLD`) to debug N150 boot or driver issues.

## Safety Guarantees
- Never writes to any other disk or partition (verifies `LoadedImage->DeviceHandle`, `DevicePath`, `BlockIo`, writable media, and `\EFI\BOOT\BOOTX64.EFI` + `\EFI\OLIVE\KERNEL.ELF`).
- Corrupted headers or checksums are ignored safely without touching existing logs.
- Partly written logs recover both the CRC-verified prefix and printable trailing bytes.
- Wi-Fi passwords in `wifi connect <ssid> <pass>` are redacted to `[REDACTED]` before mirroring, and derived keys are scrubbed from stack memory.

---

# Dual-Boot Installation on Intel N150 (Linux-Safe)

Olive OS includes a 5-step GUI Dual-Boot Installer (`Install Olive OS`, shortcut `Alt+I`, or via the Dock / App Launcher) that installs Olive OS alongside Linux on UFS/NVMe/USB drives without modifying Linux partitions or bootloaders.

## Safe Dual-Boot Workflow

1. **Boot Olive OS from USB** and open **Install Olive OS** (`Alt+I`).
2. **Choose your target disk** in Step 2 (*Partitions*). Any detected Linux (`ext2/3/4`, `btrfs`, `XFS`, `Swap`, `LVM2`, `LUKS`), Windows (`NTFS`/`MSR`), Unknown, or EFI System Partition (ESP) is automatically marked **LOCKED**.
3. **Pick an install mode**:
   - **ESP Coexist Only (Zero Repartitioning)**: copies Olive OS binaries exclusively into `/EFI/OLIVE/` on your existing ESP. No partition table changes are needed.
   - **Dual-Boot + Persistent Data**: if you have unallocated free space on the disk, create an `Olive OS Data` FAT32 partition right inside the free gap (mounted persistently at `/mnt/olive`). On 4Kn UFS drives, Olive recommends `>= 320 MiB` so FAT32 formats cleanly with 4096-byte sectors.
   - **Optional**: if you want a dedicated persistent partition and have no free space yet, shrink your Linux partition once from a Linux live USB using **GParted** (Olive OS intentionally refuses to shrink or touch Linux partitions).
4. **Bootloader Integration** (Step 3 *Dual-Boot*):
   - Writes all Olive OS boot modules to `/EFI/OLIVE/` and verifies each file byte-for-byte after writing.
   - Optionally writes `/loader/entries/olive-os.conf` for `systemd-boot`.
   - Optionally writes `/EFI/OLIVE/GRUB_40.TXT` containing ready-to-paste GRUB and `efibootmgr` snippets.
   - **Non-Olive `/EFI/BOOT/BOOTX64.EFI` protection**: if Linux/GRUB owns the fallback loader, overwriting it is locked OFF in both the UI and the kernel.
5. **Confirm & Install**: check the safety acknowledgment box and type `INSTALL`. Wait for all modules to show `verified` and the disk cache flush to complete.

## Adding Olive OS to Your Linux Boot Menu

- **systemd-boot**: automatically appears after reboot via `/loader/entries/olive-os.conf`.
- **GRUB** (`/etc/grub.d/40_custom`, then run `sudo update-grub`):
  ```text
  menuentry "Olive OS" {
      insmod part_gpt
      insmod fat
      search --no-floppy --file --set=root /EFI/OLIVE/BOOTX64.EFI
      chainloader /EFI/OLIVE/BOOTX64.EFI
  }
  ```
- **Direct UEFI NVRAM entry** (replace `/dev/sda` / `-p 1` with your ESP disk/partition):
  ```sh
  sudo efibootmgr -c -d /dev/sda -p 1 -L "Olive OS" -l "\EFI\OLIVE\BOOTX64.EFI"
  ```

## Hard Kernel Safety Guarantees
- Ring 0 (`kernel/storage/gpt.c`) unconditionally returns `OLIVE_ERR_ACCESS` for delete/format on any partition that is not explicitly classified as `OLIVE_PART_OLIVE_DATA`, and refuses to initialize any non-blank disk.
- Ring 0 (`kernel/storage/blk.c`) restricts ESP writes strictly to `/EFI/OLIVE/*`, `/loader/entries/olive-os.conf`, and `/EFI/BOOT/BOOTX64.EFI` **only** when absent or verified to be an Olive OS bootloader (checks both ASCII and UTF-16LE markers).
- All mutating `SYS_STORAGE_CTL` operations require `CAP_SYSINFO` with `RIGHT_WRITE`, and partition/install RPCs are restricted exclusively to `APP_INSTALLER`.

---

# Suspend, Resume & Laptop Lid Test (ASUS Vivobook N150)

Olive OS implements `s2idle` (Modern Standby / S0ix) suspend and resume with storage cache flushing before sleep, display/backlight blanking, Intel HDA audio muting, watchdog pausing, secondary CPU core parking (`MWAIT` when supported on bare metal, `HLT` otherwise), and CMOS RTC wall-clock resync on wake. Laptop lid state is discovered from ACPI `PNP0C0D` / `_LID` AML in userspace and monitored by the kernel against already-registered EC I/O or MMIO.

## Laptop Test Steps

1. Check sleep capabilities and discovered lid switch mapping:
   - `pm status`
   - `acpi liddebug`
2. Test timed auto-wake suspend (2 seconds):
   - `suspend 2000`
   - Verify the screen blanks, then wakes cleanly with `Resumed from s2idle: wake=timer ...`.
3. Test physical lid close/open (if `acpi liddebug` reports a mapped EC field):
   - Close the lid for 2 seconds and open it again to verify suspend/resume (or switch policies via `pm lid blank`, `pm lid ignore`, `pm lid poweroff`, or the Battery & Power menubar panel).
   - If `_LID` is unmapped on your firmware, run `savelog` after `acpi liddebug` and share `\LOG.TXT` from your Mac.
4. You can simulate lid transitions without closing the lid:
   - `pm lid blank`
   - `pm lid sim open` -> `pm lid sim closed` -> `pm lid sim open` -> `pm lid sim real` -> `pm lid suspend`
