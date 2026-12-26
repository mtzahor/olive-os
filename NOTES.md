# Olive OS — Persistent Boot Logging (Intel N150 & Mac)

Olive OS mirrors `klog` continuously into a reserved 64 KiB RAM region at `0x08000000` (verified to survive warm reset on the Intel N150). On the next warm boot, the UEFI bootloader validates that region before any allocations and saves it to `\LOG.TXT` (rotating the prior one to `\LOG.OLD`) **only on the volume it booted from**. The kernel has no storage write support.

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
