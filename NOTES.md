# Olive OS — N150 Warm-Reset RAM Marker Test (Step 1)

This build **does not write anything to disk yet**. It only probes four fixed RAM slots (`64 MiB`, `128 MiB`, `256 MiB`, `512 MiB`) before any UEFI allocations and reports on screen whether the marker survived a warm reset.

## Laptop Test Steps

1. Write `build/olive-esp.img` to your USB stick (or replace `\EFI\BOOT\BOOTX64.EFI` and `\EFI\OLIVE\*.ELF` on your existing Olive USB stick).
2. **Cold boot** the N150 laptop from the USB stick.
3. Wait for the Desktop and Terminal to appear. Near the top of Terminal you should see:
   - `WARM-RESET RAM PROBE: COLD BOOT (no previous marker)`
   - `This boot: id=0x...  seq=1  armed=... slot(s)`
   - One line per slot (`slot 0` .. `slot 3`) with its `efi=` memory type and `armed=yes/no`
   - `ACPI reset: ... (warm path: 0xCF9=0x06)`
   - Note down (or photograph) the `id=0x...` value.
4. Trigger a **warm reset**: run `reboot` in Terminal (or click Power → Restart). Do **not** power off.
5. Let the laptop boot right back into Olive OS from the same USB stick.
6. Read the probe block in Terminal (or run `ramprobe` anytime) and take a photo / note what it shows:
   - `PASS - SURVIVED (X/Y slots)` with `Prev boot: id=0x... seq=1` matching Boot 1, **or**
   - `ABSENT` / `CORRUPT` along with each slot's `efi=` type, `obs0=` value, and `armed=` status.
   - Note the `ACPI reset:` line as well (it helps confirm whether `0xCF9=0x06` works cleanly on the N150).

## Report Back
Send a photo (or the lines) of Boot 2's Terminal output (or `ramprobe`). Step 2 (mirroring `klog`, panic/watchdog resets, `savelog`, and writing `LOG.TXT` / `LOG.OLD` to the boot volume only) starts after we confirm which RAM slot(s) survive on the N150.
