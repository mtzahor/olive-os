# Olive OS

A freestanding, RAM-only, capability-based `x86_64` UEFI microkernel written in C11 and assembly, targeting pure-UEFI systems including **Intel N150** laptops (Twin Lake / Alder Lake-N, 4x Gracemont E-cores) — with zero Linux kernel code.

> **Rolling Release**: Olive OS uses a rolling-release model (inspired by Arch Linux) with no version numbers. The `main` branch always reflects the latest verified state.

## Architecture

- **UEFI Bootloader (`boot/`)**
  - Custom zero-dependency `BOOTX64.EFI` that disables the UEFI watchdog timer, locates the ACPI RSDP, configures a GOP linear framebuffer, loads `KERNEL.ELF`, `INIT.ELF`, `SHELL.ELF`, `RAMFS.ELF`, `DESKTOP.ELF`, `APPS.ELF`, `NETD.ELF`, `WALLPAPR.PAK`, and optional `RTW8851B.BIN` firmware from the FAT32 ESP into RAM, builds 4-level page tables (HHDM + `FB_VIRT` + higher-half kernel), calls `ExitBootServices()`, and jumps to `kmain`.
- **Microkernel Core (`kernel/`)**
  - **Capabilities & IPC (`kernel/cap/`)**: `CapTable` with strict monotonic rights attenuation (`SYS_CAP_DUP`), atomically refcounted kernel objects, bidirectional async **Channels** with capability handle transfer, 64-bit **Notifications**, synchronous rendezvous **Endpoints** (`Call` / `Recv` / `Reply`), zero-copy **VMOs** with W^X protection, plus `CAP_IRQ` and `CAP_MMIO`.
  - **Processes, Fault Isolation, Scheduling & SMP (`kernel/proc/`, `kernel/sched/`, `kernel/smp/`, `kernel/sys/`)**: ELF64 loader, isolated per-process lower-half address spaces with `PTE_OWNED` private frame reclamation (never double-freeing shared VMOs), per-process stack allocation, `SYSCALL`/`SYSRET` ABI, preemptive scheduler with `FXSAVE64`/`FXRSTOR64` per-thread SSE2 context switching, `SYS_CHAN_TRY_RECV`, `SYS_PROC_KILL`, `SYS_PROC_STATUS`, **Ring 0 hardware exception isolation** (catches Ring 3 `#PF`/`#DE`/`#UD`/`#GP` faults, logs `[FAULT]`, closes the faulting process's `CapTable`, wakes peer IPC waiters with `OLIVE_ERR_CLOSED`, and never panics the kernel), zombie stack reclamation, ticket spinlocks, and 4-core SMP `INIT-SIPI-SIPI` AP trampoline.
  - **Hardware Foundations (`kernel/arch/x86_64/`, `kernel/acpi/`, `kernel/pci/`, `kernel/time/`, `kernel/mm/`, `kernel/console/`)**: CPUID feature detection, `CR0.WP`, `EFER.NXE`/`SCE`, `SMEP`/`SMAP`/`UMIP`, `IA32_PAT` Write-Combining for the GOP framebuffer, per-CPU GDT + TSS (`IST1`), 256-entry IDT, ACPI (`MADT`, `HPET`, `MCFG`, `FADT` reset and clean S5 shutdown), `xAPIC`/`x2APIC` + I/O APIC routing, PCIe ECAM enumerator with 64-bit BAR sizing, HPET monotonic clock + CPUID `0x15` TSC calibration, PMM bitmap allocator, 4-level VMM, coalescing heap, GOP framebuffer console, auto-probed COM1 serial mirror, and 16 KiB `klog` ring buffer.
- **Drivers (`kernel/gpu/`, `kernel/audio/`, `kernel/storage/`, `kernel/input/`, `kernel/usb/`, `kernel/net/`)**
  - **Graphics (`kernel/gpu/intel_xe.c`, `kernel/gpu/intel_xe_bcs.c`)**: Native **Intel Gen12 Xe-LP / Display Ver 13** driver targeting **Twin Lake N150** (`8086:46D4`, 24 EUs), Alder Lake-N (`46D0`–`46D3`), and Gen12 Xe-LP (`46xx`/`A7xx`/`9Axx`/`4Cxx`) with native **1920×1080** UEFI GOP fastboot inherit (plus responsive high-DPI desktop & boot-splash scaling), GTTMMADR (BAR0) MMIO + OS-owned GGTT allocator, GT forcewake + fuse/clock telemetry (`RP_STATE_CAP`), hardware VBlank/scanline sync, tear-free double-buffered page flipping (`PLANE_SURF`/`PLANE_SURFLIVE`), 64×64 premultiplied ARGB hardware cursor plane (with safe DDB carve & `PIPESRC` scaling), BXT/CNP eDP backlight PWM control (`Alt+-` / `Alt+=`, Display popover, `brightness <5..100>`), and **Gen12 BCS0 (`0x22000`) Execlist 2D Blitter** (48-bit PPGTT, `XY_COLOR_BLT`, `XY_FAST_COPY_BLT`, `MI_FLUSH_DW` fences, `gpubench` throughput benchmark), falling back seamlessly to Write-Combining UEFI GOP on QEMU.
  - **Audio (`kernel/audio/intel_hda.c`)**: Native **Intel HD Audio** driver targeting **Alder Lake-N PCH HDA** (`8086:54C8`) and QEMU `ich9-intel-hda` (`hda-duplex`), featuring modern Intel PCH `MISCBDCGE` reset sequencing, legacy DSP bypass (`PPCTL.GPROCEN=0`), CORB/RIRB verb engine, automatic AFG/Pin/Mixer/Selector/DAC topology discovery (preferring analog Realtek ALC Speaker/Headphone codecs with `EAPD` enable over HDMI), 4-BDL 48 kHz 16-bit stereo `OSD0` DMA ring, strictly integer Q15 sine/chord synthesizer & `hda-mix` kernel thread, hardware/software volume & mute (`Alt+[` / `Alt+]` / `Alt+M`, Quick Settings popover), and Terminal `audio`/`volume`/`beep`/`chime`.
  - **Read-Only Storage (`kernel/storage/blk.c`, `fat32.c`, `ufs.c`, `nvme.c`, `kernel/usb/xhci.c`)**: Strictly read-only block layer and GPT/MBR + **FAT32** (`8.3` + VFAT LFN) parser supporting both 512-byte and 4096-byte logical sectors. Includes native **UFSHCI** (`8086:54FF` Intel Alder Lake-N UFS + QEMU `ufs`/`ufs-lu`, with Intel `PA_LOCAL_TX_LCC_ENABLE` and single-shot `DME_LINKSTARTUP` quirks), PCIe **NVMe**, and **USB Mass Storage** (xHCI Bulk-Only Transport + SCSI `READ(10)` with lock-guarded concurrency and STALL recovery). Browse mounted read-only volumes in **Files** or via Terminal `lsblk`/`diskls`/`diskcat`.
  - **Input**: Shared keyboard/HID and pointer rings, auto-probed PS/2 i8042 keyboard & AUX mouse/touchpad, USB xHCI + HID boot keyboard/mouse, and **Intel LPSS I2C-HID touchpad** (verified on ASUS Vivobook Intel N150 hardware).
  - **Networking**: Intel `e1000e` NIC driver (for QEMU) and native **Realtek RTL8851BE (`rtw89`)** WiFi driver with freestanding **WPA2-PSK / AES-128-CCMP** (`kernel/net/wifi_crypto.c`, PBKDF2-HMAC-SHA1, PRF-384, AES-KW, CCMP with self-tests).
- **Isolated Ring 3 Services & GUI (`user/`)**
  - **`init.elf` (PID 1)**: Runs capability, IPC, notification, endpoint, VMO, and automated **Ring 3 crash-isolation self-tests** (`#PF=-142`, `#DE=-128`), then spawns isolated Ring 3 servers connected via capability channels.
  - **`ramfs.elf`**: RAM-only filesystem server with write-only console and no `SYSINFO` capability.
  - **`netd.elf`**: Userspace network daemon implementing IPv4, ARP, ICMP, DHCP, DNS (multi-retry with fallback servers and caching), TCP (64 KiB window, out-of-order reassembly, retransmission), **TLS 1.3** (`X25519`, `AES-128-GCM`, `ChaCha20-Poly1305`), and HTTP/HTTPS.
  - **`desktop.elf` (Display Server & Process Host)**: Vectorized dirty-rect frosted-glass compositor with 250 Hz tick + instant input wakeup, `dt`-based spring animations (continuous Gaussian dock magnification, window snap/maximize springs, smooth wallpaper crossfades), Growing Olive Tree boot splash, `OLVW` wallpaper codec (`assets/wallpapers.pak` with 4 olive-tree and 5 theme backgrounds), 4 themes (**Olive Grove**, **Midnight Aurora**, **Desert Dusk**, and light-glass **Ivory Terrace**), frosted **App Launcher** overlay (`Alt+Space`, live search across all apps), **Olive Crash Shield** recovery cards (one-click **Restart App** after any isolated Ring 3 CPU exception), and a Wayland-style IPC/VMO surface host (`include/olive/wm_proto.h`) that brokers `ramfs`/`netd` access with strict per-app least-privilege capability grants.
  - **`apps.elf` (15 Isolated Ring 3 GUI Applications)**: Every built-in app runs in its own hardware-isolated Ring 3 process (separate `CR3` page tables, `CapTable`, stack, shared-memory surface VMO, and tear-free private backbuffer VMO):
    - **Core & System**: **Terminal** (`olive-sh` with full POSIX shell, `man`/`apropos`/`whatis`, modal `vi`/`view`/`ex` editor, native `cc`/`occ` `x86_64` ELF64 C compiler, `gpu`, `gpubench`, `brightness`, `audio`, `volume`, `beep`, `chime`, `lsblk`, `diskls`, `diskcat`, `apps`, `open`, `kill`, `crash [pf|div0|ud]`, RAMFS & network commands), **System Monitor** (live CPU/RAM sparklines, dedicated **GPU** telemetry tab with 5 acceleration badges & interactive **Bench** button, **I/O & Net** tab combining Input, Intel HDA Audio, UFS/NVMe/USB Storage & Network/WiFi, compositor FPS/dirty telemetry, live isolated process manager with End/Restart controls), **Files** (RAMFS read/write + mounted read-only FAT32 disk volume browser with directory navigation, text/hex preview & Open-in-Notes), **Olive Browser** (`http://`, `https://`, `olive://home`, `olive://network`), **Appearance Studio** (4 themes + 9 live wallpaper thumbnails + Replay Boot Tree), and **Crash Lab** (interactive hardware fault isolation sandbox).
    - **Productivity & Utilities**: **Notes** (multi-line editor with Lines/Words/Chars counter & `Ctrl+S` save), **Calculator** (scientific functions, memory & history tape), **Clock** (analog clock, Stopwatch with laps & Countdown Timer), **Paint Studio** (color palette, brush/eraser/line/rect/circle tools & olive branch canvas), **Calendar** (monthly grid with quick per-day notes), and **Converter** (Temperature, Length, Data, and Programmer `DEC`/`HEX`/`BIN`).
    - **Games**: **2048**, **Minesweeper**, and **Snake**.
  - **`shell.elf`**: Serial/fallback interactive POSIX shell (`user/lib/posix_sh.{h,c}`, `user/lib/posix_cmds.c`) sharing the same engine and utilities as the GUI Terminal.

## Build & Run

Requires LLVM/Clang (`clang`, `ld.lld`, `lld-link`), Python 3, QEMU (`qemu-system-x86_64`), and OVMF firmware (`edk2-x86_64-code.fd`).

```sh
make               # builds build/BOOTX64.EFI, kernel, user services, and build/olive-esp.img
make test          # runs headless QEMU+OVMF end-to-end verification suite
make run           # boots Olive OS in QEMU with GUI + serial on stdio
make run-headless  # boots Olive OS headless in QEMU with serial on stdio
make shots         # captures desktop screenshots from QEMU
make security-audit # checks ELF W^X/NX, Ring 0 no-FPU/SSE, RO storage, unsafe APIs, SARIF
make fuzz          # runs host LibFuzzer + ASan + UBSan suite (TARGET=..., DURATION=...)
make fault-test    # runs live QEMU fault-injection matrix (sectest, faultstorm, corrupt media, minimal HW)
```

## CI, Nightly Fuzzing, Fault Injection & Security

- **Continuous Integration (`.github/workflows/ci.yml`)**: Runs on every push/PR to `main` — clean build + QEMU end-to-end verification (`make clean && make test`), static/binary security audit, 5s-per-target LibFuzzer smoke suite, and quick QEMU `sectest` + `faultstorm` verification.
- **Nightly Fuzzing (`.github/workflows/nightly-fuzz.yml`)**: Runs daily at `02:00 UTC` across an 11-target parallel LibFuzzer + ASan + UBSan matrix (`elf`, `fat32`, `hid`, `wifi_crypto`, `net_crypto`, `http_tls`, `wp_codec`, `aml`, `posix_sh`, `vi_man`, `occ`) with cached corpora and crash artifact uploads.
- **Nightly Fault Injection & Security (`.github/workflows/nightly-fault-security.yml`)**: Runs daily at `03:00 UTC` — full QEMU fault-injection matrix (adversarial Ring 3 checks + 12-fault hardware exception storm, corrupt GPT + cyclic FAT32 + QEMU native UFS timeout injection, and degraded 1-vCPU/192 MiB minimal hardware), `tools/security_audit.py` (SARIF 2.1.0), `cppcheck`, deterministic rebuild hash verification, and GUI screenshot capture.
- **In-Guest Verification Commands**: Run `sectest` (kernel/HHDM pointer rejection, capability attenuation & escalation denial, malformed ELF W^X rejection, VMO/VMA/SMP TLB shootdown, ACPI broker bounds, syscall bounds) and `faultstorm` (3×4 isolated `#PF`/`#DE`/`#UD`/`#PF-kprobe` child exceptions) directly from the Olive Terminal.
- **Userspace ACPI & AML Parser (`include/olive/acpi.h`, `user/lib/acpi_user.{h,c}`)**: Minimal Ring 0 ACPI broker (`SYS_ACPI_INFO`, `SYS_ACPI_CTL`, `OLIVE_DIAG_ACPI`) exposing read-only firmware tables, `PM_TMR`/`PM1` telemetry, CPUID-gated Intel DTS thermal & HWP/Turbo/APERF/MPERF MSRs, read-only EC byte reads (`ECDT` or `0x62`/`0x66`), and safe power actions. A pure-integer Ring 3 AML bytecode parser discovers devices (`_HID`/`_CID`), thermal zones, and sleep states (`_S0_`–`_S5_`) for Terminal (`acpi [info|tables|devices|thermal|ec [reg]|dump <SIG>|poweroff|reboot]`), System Monitor (`I/O & Net` + CPU temp), Desktop power-button polling & menubar temperature, and serial `shell`.

### Optional Realtek RTL8851BE WiFi Firmware

Proprietary Realtek firmware (`rtw8851b_fw.bin`) is **not** stored in this repository. To bundle it into `build/olive-esp.img` for real Intel N150 hardware:

```sh
make fetch-fw      # downloads firmware/rtw8851b_fw.bin from linux-firmware
make               # automatically packs EFI/OLIVE/RTW8851B.BIN if present
```

## Flashing to USB for Intel N150

`build/olive-esp.img` is a GPT disk image containing a FAT32 EFI System Partition generated by `tools/mkimage.py`. With Secure Boot disabled:

```sh
sudo dd if=build/olive-esp.img of=/dev/rdiskX bs=4m
```

Replace `/dev/rdiskX` carefully with your target USB drive device, then boot from it in UEFI.

## License

Olive OS is licensed under the **Apache License, Version 2.0**. See [LICENSE](LICENSE) and [NOTICE](NOTICE) for full terms and third-party attributions.
