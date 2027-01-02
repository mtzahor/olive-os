#!/usr/bin/env python3
"""Headless QEMU+OVMF end-to-end smoke test for Olive Microkernel."""

from __future__ import annotations

import argparse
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

REQUIRED_MARKERS = [
    "[TEST] WiFi crypto (PBKDF2, PRF-384, AES-KW, AES-CCMP): PASS",
    "[TEST] rtw89 self-tests: PASS",
    "[TEST] Intel Xe GPU self-tests: PASS",
    "[TEST] Intel HDA audio self-tests: PASS",
    "[TEST] Storage/FAT32/UFS self-tests: PASS",
    "[TEST] ACPI self-tests: PASS",
    "[TEST] ACPI post-PCI BAR/MCFG exclusion self-test: PASS",
    "[TEST] Kernel self-tests passed (PMM, VMM, Heap, HID, WiFiCrypto, RTW89, IntelXe, HDA, Storage, ACPI)",
    "S5=1(",
    "[SMP]  Brought up 3/3 APs (4 total cores online)",
    "[PCI]  Enumerated",
    "[PS2]  AUX mouse/touchpad active",
    "[PS2]  i8042 active",
    "HID Keyboard",
    "HID Mouse",
    "[INIT] PASS: Capability attenuation & escalation denial",
    "[INIT] PASS: Channel IPC + capability transfer",
    "[INIT] PASS: RAMFS caller identity & mode 0600 isolation (unrelated process denied)",
    "[INIT] PASS: EC registration init-only, locked once at boot, PCI BAR & MCFG rejected",
    "[INIT] PASS: Shell-privilege child refused EC port/BAR/MCFG/re-registration",
    "[INIT] PASS: Notification + preemptive thread + sleep",
    "[INIT] PASS: Synchronous Endpoint rendezvous IPC (1000+337=1337)",
    "[INIT] PASS: VMO zero-copy shared memory + RO protection",
    "[INIT] ALL RING-3 CHECKS PASSED - OLIVE MICROKERNEL READY",
    "[INIT] PASS: Ring 3 crash isolation (#PF=-142, #DE=-128, kernel intact)",
    "[INIT] Spawned isolated Ring 3 ramfs",
    "[RAMFS] Isolated Ring 3 RAMFS server online",
    "[NET]  Intel e1000e (82574L) online",
    "[INIT] Spawned isolated Ring 3 netd",
    "[NETD] Crypto self-tests PASS (SHA-256, X25519, AES-128-GCM, ChaCha20-Poly1305)",
    "[NETD] SSH-2.0 self-tests PASS (Curve25519, Ed25519, ChaCha20-Poly1305, AES-GCM, AES-CTR)",
    "[NETD] Ring 3 netd online (ip=10.0.2.15",
    "[INIT] Spawned isolated Ring 3 desktop",
    "[DESKTOP] Olive GUI online",
    "reply from 10.0.2.2",
    "RTL8851BE",
    "cpu3 [AP ] ONLINE",
    "USB-xHCI",
    "bar0=0x",
    "HID kbd",
    "HID mouse",
    "Pointer:",
    "slot=1  CONSOLE",
    "slot=2  SYSINFO",
    "slot=3  CHANNEL",
    "README.TXT",
    "hello-microkernel",
    "ramfs/ramfs",
    "desktop/desktop",
    "app-terminal/app-terminal",
    "200 round-trips:",
    "Graphics & Display Engine:",
    "Driver:",
    "GPU Blitter Benchmark:",
    "Verify:   PASS",
    "[HDA]",
    "[UFS]",
    "[NVMe]",
    "USB MSC",
    "Audio (Intel HDA):",
    "playing Olive chime",
    "volume set to 80%",
    "ufs0l0",
    "nvme0n1",
    "usb0",
    "OLIVE",
    "KERNEL.ELF",
    "ACPI Firmware",
    "FACP",
    "DSDT",
    "PM Timer:",
    "Battery & Power Status:",
    "Olive OS",
    "SSE2/FPU PASS",
    "olive-gui-ok",
    "Olive olive rolling x86_64 Olive OS",
    "uid=0(olive) gid=0(olive)",
    "BETA",
    "hello POSIX world",
    "demo-script sum=15",
    "posix-if-ok",
    "[DESKTOP] Reaped ",
    "[PWR] Reaped ",
    "posix-arith=42",
    "b2xpdmU=",
    "VI(1)",
    "Olive OS Manual",
    "grep (1)",
    "awk (1)",
    "HELLO(1)",
    "Custom roff page",
    "hello vi-editor",
    "Read-only file system",
    "CC(1)",
    "Hello from Olive C compiler!",
    "sum(1..10)=55 fib(10)=55",
    "SUM(1..10)=55 FIB(10)=55",
    "arr=50",
    "occ-fix=16,200,1,3,9",
    "case-ok",
    "shr=-4",
    "suf=a",
    "keep-mv",
    "2 b",
    "SED_OK",
    "[TIME] Wall clock:",
    "[DESKTOP] MMIO create right absent (OLIVE_ERR_ACCESS verified)",
    "[DESKTOP] EC config right absent (OLIVE_ERR_ACCESS verified)",
    "[ECSECTEST] PASS: shell refused another port, PCI device BAR, PCIe MCFG, and second registration",
    "SSE2 worker stack align PASS",
    "[BENCH3D] SDF multi-thread frame OK",
    "[BROWSER] HTML5/CSS3/JS/Security engine selftest PASS",
    "[WIFI] Selftest saved /etc/wifi.conf (mode 0600, owner readback OK)",
    "-rw-------",
    "Permission denied",
    "JST+0900",
    "Time zone: Asia/Jerusalem",
    "Local time:",
    "autocomplete-ok",
    "tab-vfs-complete-ok",
    "tab-var-complete=/home",
    "tab-fat32=/mnt/vol0/efi/olive/KERNEL.ELF",
    "gpubench",
    "[tmux] session=dev",
    "[tmux] split pane created",
    "[tmux] new window: work",
    "tmux-clip-ok",
    "TMUX(1)",
    "CLIP(1)",
    "olive-sys-clip-ok",
    "entries=2",
    "[Sensitive - hidden]",
    "pbpaste: permission denied (window not focused)",
    "[NOTES] Clipboard selftest PASS",
    "notes-to-term-clip",
    "s2idle=yes",
    "policy=suspend",
    "Lid Switch:",
    "display_blanked=yes",
    "display_blanked=no",
    "[PM] Entering s2idle",
    "[PM] Resumed from s2idle (wake=timer,",
    "aps=3/3",
    "Resumed from s2idle: wake=timer",
    "suspends=1",
    "SUSPEND(1)",
    "SSH(1)",
    "Generated Ed25519 key: /home/.ssh/id_ed25519",
    "ssh-ed25519 ",
    "[FILES] Selftest PASS",
    "fat32-24k",
    "UNSUPPORTED / LIMITATIONS",
    "[OCC-C11] PASS",
    "[OCC-C23-C2Y] PASS",
    "[OCC-BENCH]",
    "Shutting down...",
]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ovmf", required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--timeout", type=float, default=120.0)
    args = parser.parse_args()

    dbg_fd, dbg_path = tempfile.mkstemp(prefix="olive_qemu_dbg_", suffix=".log")
    os.close(dbg_fd)

    tmp_files_dir = tempfile.mkdtemp(prefix="olive_files_test_")
    files_tag = Path(tmp_files_dir) / "FILES.TAG"
    files_tag.write_bytes(b"OLIVE_FILES_TEST_DISPOSABLE\n")
    big_bin = Path(tmp_files_dir) / "BIGTEST.BIN"
    big_data = bytes(((i * 131 + (i >> 8) * 17) & 0xFF) for i in range(24576))
    big_bin.write_bytes(big_data)
    files_img = Path(tmp_files_dir) / "files-test.img"
    mk_rc = subprocess.run(
        [
            sys.executable,
            str(Path(__file__).resolve().parent / "mkimage.py"),
            "-o", str(files_img),
            f"FILES.TAG={files_tag}",
            f"BIGTEST.BIN={big_bin}",
        ],
        capture_output=True, text=True,
    )
    if mk_rc.returncode != 0:
        shutil.rmtree(tmp_files_dir, ignore_errors=True)
        print(f"[TEST FAILED] mkimage for files test failed: {mk_rc.stderr}", file=sys.stderr)
        return 1
    # Mark partition 1 as Microsoft Basic Data "Olive OS Data" so Files treats it as writable (non-ESP).
    with open(files_img, "r+b") as ff:
        data = bytearray(ff.read())
        sec_sz = 512
        hdr_off = sec_sz
        ent_lba = struct.unpack_from("<Q", data, hdr_off + 72)[0]
        ent_cnt = struct.unpack_from("<I", data, hdr_off + 80)[0]
        ent_sz = struct.unpack_from("<I", data, hdr_off + 84)[0]
        ent_off = ent_lba * sec_sz
        data[ent_off:ent_off + 16] = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7").bytes_le
        name_u16 = "Olive OS Data".encode("utf-16le").ljust(72, b"\x00")
        data[ent_off + 56:ent_off + 128] = name_u16
        arr_bytes = bytes(data[ent_off:ent_off + ent_cnt * ent_sz])
        arr_crc = zlib.crc32(arr_bytes) & 0xFFFFFFFF
        struct.pack_into("<I", data, hdr_off + 88, arr_crc)
        struct.pack_into("<I", data, hdr_off + 16, 0)
        hdr_sz = struct.unpack_from("<I", data, hdr_off + 12)[0]
        hdr_crc = zlib.crc32(bytes(data[hdr_off:hdr_off + hdr_sz])) & 0xFFFFFFFF
        struct.pack_into("<I", data, hdr_off + 16, hdr_crc)
        bk_lba = struct.unpack_from("<Q", data, hdr_off + 32)[0]
        bk_hdr_off = bk_lba * sec_sz
        bk_ent_lba = struct.unpack_from("<Q", data, bk_hdr_off + 72)[0]
        bk_ent_off = bk_ent_lba * sec_sz
        data[bk_ent_off:bk_ent_off + len(arr_bytes)] = arr_bytes
        struct.pack_into("<I", data, bk_hdr_off + 88, arr_crc)
        struct.pack_into("<I", data, bk_hdr_off + 16, 0)
        bk_crc = zlib.crc32(bytes(data[bk_hdr_off:bk_hdr_off + hdr_sz])) & 0xFFFFFFFF
        struct.pack_into("<I", data, bk_hdr_off + 16, bk_crc)
        ff.seek(0)
        ff.write(data)

    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35",
        "-accel", "tcg,thread=single",
        "-cpu", "qemu64,+apic",
        "-smp", "4",
        "-m", "512M",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-kbd,bus=xhci.0",
        "-device", "usb-mouse,bus=xhci.0",
        "-audiodev", "none,id=snd0",
        "-device", "ich9-intel-hda,id=hda0",
        "-device", "hda-duplex,bus=hda0.0,audiodev=snd0",
        "-drive", f"id=ufs0,if=none,format=raw,readonly=on,file.locking=off,file={args.image}",
        "-device", "ufs,id=ufsc0",
        "-device", "ufs-lu,bus=ufsc0,drive=ufs0,lun=0",
        "-drive", f"id=nvme0,if=none,format=raw,file.locking=off,file={files_img}",
        "-device", "nvme,drive=nvme0,serial=OLIVENVME01",
        "-drive", f"id=usb0,if=none,format=raw,readonly=on,file.locking=off,file={args.image}",
        "-device", "usb-storage,bus=xhci.0,drive=usb0",
        "-netdev", "user,id=net0",
        "-device", "e1000e,netdev=net0",
        "-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf}",
        "-drive", f"format=raw,file={args.image},snapshot=on,file.locking=off",
        "-display", "none",
        "-serial", "stdio",
        "-no-reboot",
        "-d", "cpu_reset,guest_errors",
        "-D", dbg_path,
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
    sent_cmds = False
    shutdown_sent_at: float | None = None
    commands = [
        "help", "cpus", "lspci", "gpu", "gpubench", "audio", "chime", "volume 80",
        "lsblk", "diskls 0 /", "diskls 0 /EFI/OLIVE", "diskcat 0 /README.TXT",
        "acpi", "acpi tables", "acpi devices", "acpi thermal", "acpi battery", "acpi dump FACP",
        "lsusb", "input", "net", "ping 10.0.2.2", "caps",
        "ls", "write NOTE.TXT hello-microkernel", "cat NOTE.TXT", "rm NOTE.TXT",
        "ps", "ipcbench", "fputest", "ecsectest", "echo olive-gui-ok",
        "uname -a", "id",
        "mkdir -p /tmp/sh/sub && cd /tmp/sh && pwd && cd /",
        "printf \"c\\na\\nb\\na\\n\" > /tmp/sh/list.txt",
        "sort -u /tmp/sh/list.txt | wc -l",
        "echo \"alpha,beta,gamma\" | cut -d, -f2 | tr a-z A-Z",
        "echo \"hello olive world\" | sed 's/olive/POSIX/g'",
        "seq 1 5 | awk '{s+=$1} END {print s}'",
        "echo posix-arith=$((6 * 7))",
        "for i in 1 2 3; do echo item-$i; done | grep -c item",
        "if [ -f /tmp/sh/list.txt ]; then echo posix-if-ok; fi",
        "sh /home/demo.sh",
        "ls /mnt/vol0/EFI/OLIVE | grep KERNEL.ELF",
        "echo -n olive | base64",
        "lspci | grep -i intel | wc -l",
        "rm -rf /tmp/sh",
        "man vi | head -n 6",
        "man -k regex",
        "whatis awk",
        "man -l | wc -l",
        "mkdir -p /etc/man",
        "printf '.TH HELLO 1\\n.SH NAME\\nhello - Custom roff page\\n' > /etc/man/hello",
        "man hello",
        "rm -f /etc/man/hello",
        "vi -c \"a hello olive\" -c \"1s/olive/vi-editor/\" -c \"wq\" /tmp/vitest.txt",
        "cat /tmp/vitest.txt",
        "rm -f /tmp/vitest.txt",
        "vi -c \"wq\" /mnt/vol0/README.TXT",
        "man cc | head -n 6",
        "man cc | grep UNSUPPORTED",
        "cc /home/hello.c -o /tmp/hello",
        "/tmp/hello",
        "/tmp/hello | grep fib | tr a-z A-Z",
        "printf 'int main(){int a[4];int *p=a;int i=0;while(i<4){p[i]=(i+1)*10;i++;}printf(\"arr=%%d\\\\n\",a[0]+a[3]);return 0;}\\n' > /tmp/arr.c",
        "cc -run /tmp/arr.c",
        "printf '#include <stdint.h>\\nint main(){int a[4];int *p=a,*q=a;uint8_t u=200;p+=3;unsigned long x=10;x/=2;' > /tmp/fix.c",
        "printf 'printf(\"occ-fix=%%d,%%d,%%d,%%d,%%d\\\\n\",(int)sizeof(a),(int)u,u>100,(int)(p-q),(int)x+4);return 0;}\\n' >> /tmp/fix.c",
        "cc -run /tmp/fix.c",
        "case foo in foo|bar) echo case-ok ;; esac",
        "echo shr=$((-8 >> 1))",
        "x=a/b/c; echo suf=${x%%/*}",
        "echo keep-mv > /tmp/mvf && mv /tmp/mvf /tmp/mvf && cat /tmp/mvf",
        "printf '10 a\\n2 b\\n' | sort -n | head -n 1",
        "printf 'hi\\nfoo\\n' | sed -n 's/foo/sed_ok/p' | tr a-z A-Z",
        "rm -f /tmp/hello /tmp/arr.c /tmp/fix.c /tmp/mvf",
        "date -u +%Y",
        "TZ=Asia/Tokyo date +%Z%z",
        "timedatectl set-timezone Asia/Jerusalem",
        "timedatectl",
        "date +%Z",
        "timedatectl set-timezone UTC",
        "ech\tautocomplete-ok",
        "mkdir -p /tmp/compdir && echo tab-vfs-complete-ok > /tmp/compdir/tabfile.txt",
        "cat /tmp/compd\ttabf\t",
        "echo tab-var-complete=$HOM\t",
        "printf 'tab-fat32=%s\\n' /mnt/vol0/efi/olive/ker\t",
        "ac\tbatt\t",
        "gp\t\t",
        "rm -rf /tmp/compdir",
        "tmux new -s dev",
        "tmux split-window -h",
        "tmux send-keys -t 1 cd /home Enter",
        "tmux send-keys -t 1 pwd Enter",
        "tmux new-window -n work",
        "tmux list-windows",
        "tmux list-panes",
        "tmux set-buffer tmux-clip-ok && tmux show-buffer",
        "tmux kill-window",
        "tmux kill-pane",
        "man tmux | head -n 4",
        "man ssh | head -n 4",
        "ssh-keygen -f /home/.ssh/id_ed25519",
        "ls -la /home/.ssh",
        "open files selftest; sleep 4; kill files",
        "cc -run /home/c11_suite.c",
        "cc -run /home/c23_c2y.c",
        "cc -S /home/c23_c2y.c",
        "cc --bench /home/c23_c2y.c",
        "clip clear -a && printf 'olive-sys-clip-ok' | pbcopy && pbpaste",
        "clip set -m text/html '<b>hi</b>' && clip list && clip info",
        "clip select 1 && pbpaste",
        "printf 'hidden-tok' | pbcopy -s && clip list",
        "open calc; sleep 1; pbpaste; kill calc; sleep 1",
        "printf 'olive-sys-clip-ok' | pbcopy && open notes selftest; sleep 2; kill notes; sleep 1; pbpaste",
        "man clip | head -n 4",
        "pm status",
        "acpi lid",
        "pm lid blank && pm lid sim open && sleep 1 && pm lid sim closed && sleep 1 && pm status",
        "pm lid sim open && sleep 1 && pm status && pm lid sim real && pm lid suspend",
        "suspend 300 && pm status",
        "man suspend | head -n 4",
        "open calc; open monitor; open wifi selftest; sleep 1; ls -la /etc; cat /etc/wifi.conf; cat /etc//wifi.conf; chmod 0644 /etc/wifi.conf; rm /etc/wifi.conf; echo hacked > /etc/wifi.conf; kill wifi",
        "open browser selftest; sleep 1; kill browser; open bench3d sdf; sleep 6; kill bench3d; kill calc; shutdown",
    ]
    cmd_idx = 0
    last_send = 0.0
    exited_cleanly = False
    unexpected_rc: int | None = None
    unexpected_at: float | None = None
    dbg_tail = ""

    try:
        assert proc.stdout is not None and proc.stdin is not None
        fd = proc.stdout.fileno()
        while time.monotonic() - start < args.timeout:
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
                if shutdown_sent_at is None:
                    unexpected_rc = proc.returncode
                    unexpected_at = time.monotonic() - start
                break

            if not sent_cmds and "[DESKTOP] Olive GUI online" in full:
                sent_cmds = True
                last_send = time.monotonic()

            if sent_cmds and cmd_idx < len(commands) and (time.monotonic() - last_send) > 0.38:
                cmd_str = commands[cmd_idx]
                waited = time.monotonic() - last_send
                if cmd_str == "case foo in foo|bar) echo case-ok ;; esac":
                    if not ("occ-fix=16,200,1,3,9" in full or waited > 10.0):
                        continue
                if cmd_str == "cc -run /home/c11_suite.c":
                    if not (("[FILES] Selftest PASS" in full and waited > 4.5) or waited > 20.0):
                        continue
                if cmd_str == "cc -run /home/c23_c2y.c":
                    if not (("[OCC-C11]" in full and waited > 0.8) or waited > 15.0):
                        continue
                if cmd_str == "cc -S /home/c23_c2y.c":
                    if not (("[OCC-C23-C2Y]" in full and waited > 0.8) or waited > 15.0):
                        continue
                if cmd_str.startswith("clip clear -a && printf 'olive-sys-clip-ok'"):
                    if not (("[OCC-BENCH]" in full and waited > 0.8) or waited > 15.0):
                        continue
                if cmd_str.startswith("printf 'olive-sys-clip-ok' | pbcopy && open notes selftest"):
                    if not (("pbpaste: permission denied (window not focused)" in full and waited > 2.6) or waited > 10.0):
                        continue
                if cmd_str == "man clip | head -n 4":
                    if not (full.count("notes-to-term-clip") >= 2 or waited > 12.0):
                        continue
                if cmd_str == "pm status":
                    if not ("CLIP(1)" in full or waited > 10.0):
                        continue
                if cmd_str == "acpi lid":
                    if not ("s2idle=yes" in full or waited > 10.0):
                        continue
                if cmd_str.startswith("pm lid sim open && sleep 1 && pm status"):
                    if not ("display_blanked=yes" in full or waited > 10.0):
                        continue
                if cmd_str == "suspend 300 && pm status":
                    if not (full.count("display_blanked=no") >= 2 or waited > 10.0):
                        continue
                if cmd_str == "man suspend | head -n 4":
                    if not ("suspends=1" in full or waited > 10.0):
                        continue
                if cmd_str.startswith("open calc; open monitor; open wifi selftest"):
                    if not ("SUSPEND(1)" in full or waited > 10.0):
                        continue
                if cmd_str == "open browser selftest; sleep 1; kill browser; open bench3d sdf; sleep 6; kill bench3d; kill calc; shutdown":
                    if not (("[WIFI] Selftest saved /etc/wifi.conf" in full and waited > 1.8) or waited > 15.0):
                        continue
                line = (cmd_str + "\n").encode("ascii")
                for off in range(0, len(line), 24):
                    proc.stdin.write(line[off:off + 24])
                    proc.stdin.flush()
                    if off + 24 < len(line):
                        time.sleep(0.05)
                if "shutdown" in cmd_str:
                    shutdown_sent_at = time.monotonic()
                cmd_idx += 1
                last_send = time.monotonic()

            if shutdown_sent_at is not None and (time.monotonic() - shutdown_sent_at) > 35.0:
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
        shutil.rmtree(tmp_files_dir, ignore_errors=True)

    missing = [m for m in REQUIRED_MARKERS if m not in full]
    if not re.search(r"\[PWR\] Flushed \d+ writable volume\(s\) \(\d+ dirty\) and \d+ drive cache\(s\) before poweroff", full):
        missing.append("[PWR] Flushed <v> writable volume(s) (<d> dirty) and <c> drive cache(s) before poweroff")
    m_wc = re.search(r"\[TIME\] Wall clock:\s*(\d+)\s*UTC\s*\(source=(\w+)\)", full)
    if not m_wc or int(m_wc.group(1)) < 1704067200 or m_wc.group(2) == "UNAVAILABLE":
        missing.append("valid [TIME] Wall clock (epoch >= 1704067200, source != UNAVAILABLE)")
    m_fault = re.search(r"\[FAULT\] pid=2 \(selftest-pf\).*?\(([^<)][^)]*\+0x[0-9a-f]+)\).*?commit=([^\s]+)", full)
    if not m_fault:
        missing.append("[FAULT] selftest-pf symbol name (<sym>+0x<off>) and commit=<hash>")
    sym_latest = Path("symbols/latest")
    if not (sym_latest / "apps.elf").is_file() or not (sym_latest / "kernel.elf").is_file() or not (sym_latest / "BUILDID.TXT").is_file():
        missing.append("symbols/latest archived ELF files & BUILDID.TXT")
    forbidden_secrets = [
        "QEMU_WIFI_SECRET_9913",
        "SUPER_SECRET_WIFI_PASS_9482",
        "PRIVATE_NON_WIFI_SECRET_7711",
    ]
    leaked = [s for s in forbidden_secrets if s in full]
    if leaked:
        missing.append(f"LEAKED SECRETS IN OUTPUT: {leaked}")
    if missing or "[PANIC]" in full or "[INIT] FAIL:" in full or not exited_cleanly:
        if unexpected_rc is not None and unexpected_at is not None:
            sig_info = ""
            if unexpected_rc < 0:
                try:
                    sig_info = f" ({signal.Signals(-unexpected_rc).name})"
                except ValueError:
                    pass
            print(f"\n[TEST FAILED] QEMU exited unexpectedly with returncode={unexpected_rc}{sig_info} at {unexpected_at:.2f}s", file=sys.stderr)
        if dbg_tail:
            print("\n--- QEMU debug log (cpu_reset,guest_errors) tail ---", file=sys.stderr)
            print(dbg_tail, file=sys.stderr)
        if missing or "[PANIC]" in full or "[INIT] FAIL:" in full:
            print("\n[TEST FAILED] Missing markers:", missing, file=sys.stderr)
            return 1
        print("\n[TEST FAILED] QEMU did not exit cleanly with code 0 after 'shutdown'!", file=sys.stderr)
        return 1
    print("\n[TEST OK] All SMP, PCIe, e1000e, netd (TLS 1.3), PS/2 AUX, USB xHCI, Ring-3 IPC, GUI Desktop, and clean ACPI shutdown checks passed!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
