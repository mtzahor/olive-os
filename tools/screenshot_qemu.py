#!/usr/bin/env python3
"""Capture headless QEMU+OVMF screenshots showcasing Olive OS multi-process apps."""

from __future__ import annotations

import argparse
import os
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_installer


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ovmf", default="/opt/homebrew/share/qemu/edk2-x86_64-code.fd")
    parser.add_argument("--image", default="build/olive-esp.img")
    parser.add_argument("--out", default="build/shots")
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)
    out_abs = os.path.abspath(args.out)

    td = tempfile.TemporaryDirectory(prefix="olive_shots_")
    linux_disk = Path(td.name) / "linux_laptop.img"
    test_installer.create_simulated_linux_disk(linux_disk)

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
        "-drive", f"id=ufs1,if=none,format=raw,readonly=off,file.locking=off,file={linux_disk}",
        "-device", "ufs,id=ufsc0",
        "-device", "ufs-lu,bus=ufsc0,drive=ufs0,lun=0",
        "-device", "ufs-lu,bus=ufsc0,drive=ufs1,lun=1",
        "-drive", f"id=nvme0,if=none,format=raw,readonly=on,file.locking=off,file={args.image}",
        "-device", "nvme,drive=nvme0,serial=OLIVENVME01",
        "-drive", f"id=usb0,if=none,format=raw,readonly=on,file.locking=off,file={args.image}",
        "-device", "usb-storage,bus=xhci.0,drive=usb0",
        "-netdev", "user,id=net0",
        "-device", "e1000e,netdev=net0",
        "-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf}",
        "-drive", f"format=raw,file={args.image},snapshot=on,file.locking=off",
        "-display", "none",
        "-no-reboot",
        "-chardev", "stdio,mux=on,id=c0,signal=off",
        "-serial", "chardev:c0",
        "-mon", "chardev=c0,mode=readline",
    ]

    p = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=0,
    )
    full = ""

    def pump(seconds: float) -> None:
        nonlocal full
        assert p.stdout is not None
        fd = p.stdout.fileno()
        t0 = time.monotonic()
        while time.monotonic() - t0 < seconds:
            r, _, _ = select.select([fd], [], [], 0.05)
            if r:
                d = os.read(fd, 65536)
                if not d:
                    return
                full += d.decode("utf-8", errors="replace")

    def mon_cmd(line: str, wait: float = 0.5) -> None:
        assert p.stdin is not None
        p.stdin.write(b"\x01c")
        pump(0.35)
        p.stdin.write((line + "\n").encode("ascii"))
        pump(wait)
        p.stdin.write(b"\x01c")
        pump(0.35)

    def shot(filename: str) -> None:
        path = os.path.join(out_abs, filename)
        mon_cmd(f"screendump {path} -f png", wait=1.3)
        print(f"[SHOT] {path}", flush=True)

    def shot_fast(filename: str) -> None:
        path = os.path.join(out_abs, filename)
        assert p.stdin is not None
        p.stdin.write(b"\x01c")
        pump(0.12)
        p.stdin.write(f"screendump {path} -f png\n".encode("ascii"))
        pump(0.9)
        p.stdin.write(b"\x01c")
        pump(0.12)
        print(f"[SHOT] {path}", flush=True)

    def sendkey(key: str, wait: float = 0.9) -> None:
        mon_cmd(f"sendkey {key}", wait=wait)

    def type_cmd(line: str, wait: float = 1.2) -> None:
        assert p.stdin is not None
        p.stdin.write((line + "\n").encode("ascii"))
        p.stdin.flush()
        pump(wait)

    def wait_marker(marker: str, timeout: float = 60.0) -> bool:
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout and marker not in full:
            if p.poll() is not None:
                return False
            pump(0.08)
        return marker in full

    try:
        if wait_marker("[DESKTOP] Boot splash bloom", 60.0):
            shot_fast("00_bootsplash_bloom.png")
        else:
            print("[SHOT WARN] Missed Boot splash bloom marker", file=sys.stderr)

        if not wait_marker("[DESKTOP] Olive GUI online", 60.0):
            print("[SHOT ERROR] Timed out waiting for desktop:\n" + full[-1200:], file=sys.stderr)
            return 1
        pump(1.2)

        # 1. Desktop with out-of-process Terminal showing ps & isolated PIDs
        type_cmd("ps", wait=1.0)
        type_cmd("caps", wait=1.0)
        shot("01_desktop_multiproc.png")

        # 1b. Modal vi editor open on /home/demo.sh
        type_cmd("vi /home/demo.sh", wait=1.1)
        shot("11_vi_editor.png")
        type_cmd(":q", wait=0.8)

        # 2. Frosted App Launcher overlay (Alt+Space) showing all 15 apps
        sendkey("alt-spc", wait=1.2)
        shot("02_launcher_15apps.png")
        sendkey("esc", wait=0.7)

        # 3. Clock + Paint Studio in separate processes (side-by-side)
        type_cmd("open clock", wait=1.1)
        sendkey("alt-1", wait=0.5)
        type_cmd("open paint", wait=1.2)
        sendkey("alt-8", wait=0.6)
        sendkey("alt-9", wait=0.7)
        shot("03_clock_paint.png")

        # 4. Calendar + Converter + Calculator (clean side-by-side trio!)
        sendkey("alt-1", wait=0.5)
        type_cmd("kill clock", wait=0.6)
        type_cmd("kill paint", wait=0.6)
        type_cmd("open calendar", wait=1.0)
        sendkey("alt-1", wait=0.5)
        type_cmd("open converter", wait=1.0)
        sendkey("alt-1", wait=0.5)
        type_cmd("open calc", wait=1.0)
        sendkey("alt-tab", wait=0.4)
        sendkey("alt-tab", wait=0.4)
        shot("04_calendar_converter.png")

        # 5. Games Suite: 2048 + Minesweeper + Snake side-by-side!
        sendkey("alt-1", wait=0.5)
        type_cmd("kill calendar", wait=0.5)
        type_cmd("kill converter", wait=0.5)
        type_cmd("kill calc", wait=0.5)
        type_cmd("open 2048", wait=1.0)
        sendkey("alt-1", wait=0.5)
        type_cmd("open mines", wait=1.0)
        sendkey("alt-1", wait=0.5)
        type_cmd("open snake", wait=1.1)
        sendkey("alt-tab", wait=0.4)
        sendkey("alt-tab", wait=0.4)
        shot("05_games_suite.png")

        # 6. Crash Lab + System Monitor side-by-side
        sendkey("alt-1", wait=0.5)
        type_cmd("kill 2048", wait=0.5)
        type_cmd("kill mines", wait=0.5)
        type_cmd("kill snake", wait=0.5)
        type_cmd("open monitor", wait=1.1)
        sendkey("alt-1", wait=0.5)
        type_cmd("open crashlab", wait=1.1)
        shot("06_monitor_crashlab.png")

        # 7. Real hardware #PF crash isolation & Crash Shield Recovery Card!
        sendkey("alt-1", wait=0.5)
        type_cmd("kill crashlab", wait=0.6)
        type_cmd("crash", wait=1.4)
        shot("07_crash_shield.png")

        # 8. Midnight Aurora theme + Browser + Notes
        sendkey("alt-t", wait=2.1)
        sendkey("alt-6", wait=1.2)
        sendkey("alt-4", wait=1.1)
        shot("08_theme_aurora_browser.png")

        # 9. Ivory Terrace light glass theme + Appearance Studio
        sendkey("alt-t", wait=1.9)
        sendkey("alt-t", wait=2.1)
        sendkey("alt-7", wait=1.4)
        shot("09_theme_ivory_appearance.png")

        # 10. Battery & Power Panel popover (Alt+B)
        sendkey("alt-b", wait=1.2)
        shot("10_battery_panel.png")
        sendkey("esc", wait=0.6)

        # 12. Wi-Fi Selector & Connection Manager app (Alt+W) across all 4 themes
        sendkey("alt-w", wait=1.3)
        shot("12_wifi_ivory_theme.png")
        sendkey("alt-t", wait=2.0)
        shot("13_wifi_olive_theme.png")
        sendkey("alt-t", wait=2.0)
        shot("14_wifi_aurora_theme.png")
        sendkey("alt-t", wait=2.0)
        shot("15_wifi_dusk_theme.png")

        # 16. Safe Dual-Boot Installer (Alt+I) — Welcome & Partitions views
        sendkey("alt-t", wait=1.8)
        sendkey("alt-t", wait=1.8)
        sendkey("alt-i", wait=1.5)
        shot("16_installer_welcome.png")
        sendkey("ret", wait=1.3)
        shot("17_installer_partitions.png")
    finally:
        p.kill()
        p.wait()
        td.cleanup()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
