#!/usr/bin/env python3
"""Capture headless QEMU+OVMF screenshots of the Olive OS boot splash and GUI."""

from __future__ import annotations

import argparse
import os
import select
import subprocess
import sys
import time


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ovmf", default="/opt/homebrew/share/qemu/edk2-x86_64-code.fd")
    parser.add_argument("--image", default="build/olive-esp.img")
    parser.add_argument("--out", default="build/shots")
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)
    out_abs = os.path.abspath(args.out)

    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35,accel=tcg",
        "-cpu", "qemu64,+apic,+x2apic",
        "-smp", "4",
        "-m", "512M",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-kbd,bus=xhci.0",
        "-device", "usb-mouse,bus=xhci.0",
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
        mon_cmd(f"screendump {path} -f png", wait=1.2)
        print(f"[SHOT] {path}", flush=True)

    def sendkey(key: str, wait: float = 0.8) -> None:
        mon_cmd(f"sendkey {key}", wait=wait)

    def type_cmd(line: str, wait: float = 1.6) -> None:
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
        # 1. Capture Ring 3 Growing Olive Tree mid-growth
        if not wait_marker("[DESKTOP] Boot splash start", 60.0):
            print("[SHOT ERROR] Timed out waiting for boot splash start:\n" + full[-1200:], file=sys.stderr)
            return 1
        pump(0.75)
        shot("00a_boot_grow.png")

        # 2. Capture full bloom olive tree (replay cleanly or catch bloom)
        if not wait_marker("[DESKTOP] Olive GUI online", 60.0):
            print("[SHOT ERROR] Timed out waiting for desktop:\n" + full[-1200:], file=sys.stderr)
            return 1
        pump(1.4)
        shot("01_desktop_olive.png")

        # Trigger bootsplash replay and catch full bloom
        assert p.stdin is not None
        p.stdin.write(b"bootsplash\n")
        p.stdin.flush()
        pump(1.55)
        shot("00b_boot_bloom.png")
        pump(2.0)

        # 3. Showcase Moonlit Sanctuary olive tree unobstructed before opening Appearance Studio
        type_cmd("wallpaper 1", wait=1.8)
        shot("03_olive_moonlit.png")

        # 4. Open Appearance Studio (Alt+7) showing all 9 live thumbnails
        type_cmd("wallpaper 0", wait=1.6)
        sendkey("alt-7", wait=1.8)
        shot("02_appearance_studio.png")

        # 5. Midnight Aurora theme + Nordic Fjord Aurora + Browser & Monitor
        sendkey("alt-t", wait=2.2)
        sendkey("alt-6", wait=1.4)
        sendkey("alt-2", wait=1.2)
        shot("04_theme_aurora.png")

        # 6. Desert Dusk theme + Terracotta Dunes + Files & Calculator
        sendkey("alt-t", wait=2.2)
        sendkey("alt-3", wait=1.2)
        sendkey("alt-5", wait=1.2)
        shot("05_theme_dusk.png")

        # 7. Ivory Terrace light glass theme + Appearance Studio + Notes
        sendkey("alt-t", wait=2.2)
        sendkey("alt-4", wait=1.2)
        sendkey("alt-7", wait=1.6)
        shot("06_theme_ivory.png")
    finally:
        p.kill()
        p.wait()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
