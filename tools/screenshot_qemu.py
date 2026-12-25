#!/usr/bin/env python3
"""Capture headless QEMU+OVMF screenshots of the Olive GUI desktop (stdlib only)."""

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
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                d = os.read(fd, 65536)
                if not d:
                    return
                full += d.decode("utf-8", errors="replace")

    def mon_cmd(line: str, wait: float = 0.6) -> None:
        assert p.stdin is not None
        p.stdin.write(b"\x01c")
        pump(0.5)
        p.stdin.write((line + "\n").encode("ascii"))
        pump(wait)
        p.stdin.write(b"\x01c")
        pump(0.5)

    def shot(filename: str) -> None:
        path = os.path.join(out_abs, filename)
        mon_cmd(f"screendump {path} -f png", wait=1.5)
        print(f"[SHOT] {path}", flush=True)

    def sendkey(key: str, wait: float = 0.8) -> None:
        mon_cmd(f"sendkey {key}", wait=wait)

    try:
        t0 = time.monotonic()
        while time.monotonic() - t0 < 60.0 and "[DESKTOP] Olive GUI online" not in full:
            if p.poll() is not None:
                print("[SHOT ERROR] QEMU exited early:\n" + full[-1200:], file=sys.stderr)
                return 1
            pump(0.3)

        if "[DESKTOP] Olive GUI online" not in full:
            print("[SHOT ERROR] Timed out waiting for desktop:\n" + full[-1200:], file=sys.stderr)
            return 1

        pump(1.8)
        shot("01_desktop.png")

        # Open Browser (Alt+6)
        sendkey("alt-6", wait=1.8)
        shot("02_browser.png")

        # Open Calculator (Alt+5) and Files (Alt+3)
        sendkey("alt-5", wait=1.2)
        sendkey("alt-3", wait=1.2)
        shot("03_apps.png")

        # Move relative mouse cursor down toward the dock center
        mon_cmd("mouse_move 0 180", wait=0.4)
        mon_cmd("mouse_move 0 160", wait=0.4)
        mon_cmd("mouse_move 0 120", wait=0.8)
        shot("04_dock_hover.png")

        # Cycle theme -> Midnight Aurora (Slate)
        sendkey("alt-t", wait=1.5)
        shot("05_theme_slate.png")

        # Cycle theme -> Desert Dusk (Amber)
        sendkey("alt-t", wait=1.5)
        shot("06_theme_amber.png")
    finally:
        p.kill()
        p.wait()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
