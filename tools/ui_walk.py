#!/usr/bin/env python3
"""Drive the device's UI over serial and capture what the panel shows.

Each step presses keys through the console's K command (which pulls the real key
pins low, so the firmware runs its normal key handling), waits for the device to
go quiet, then dumps the frame on the panel with F and saves it as a PNG. The
timing lines the firmware logs for the step are printed alongside.

Usage:
    ui_walk.py [--out DIR] [--port DEV] [--quiet SECONDS] label=keys [label=keys ...]

    keys:  b = BOOT tap   p = PWR tap   B = BOOT hold (back)   , = 0.3 s pause
           an empty value (label=) captures the screen without pressing anything
           a value starting with ':' is sent as a raw console command (label=:R)

Example:
    ui_walk.py --out /tmp/walk home= todo=b menu_row=b menu=p back=B
"""
import argparse
import glob
import os
import re
import sys
import time

import serial
from PIL import Image

W = H = 200
ROW_BYTES = W // 8
INTERESTING = ("[key]", "[epd]", "[ui]", "[state]", "[sim]", "[ask]", "[boot]", "[sleep]")


def find_port():
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    if not ports:
        raise SystemExit("no /dev/cu.usbmodem* port: is the device awake and plugged in?")
    return ports[0]


class Device:
    def __init__(self, port):
        self.ser = serial.Serial(port, 115200, timeout=0.05)
        self.buf = b""
        time.sleep(0.3)
        self.ser.reset_input_buffer()

    def send(self, cmd):
        self.ser.write((cmd + "\n").encode())
        self.ser.flush()

    def lines_until(self, done, quiet, limit):
        """Collects lines until `done(line)` is true, or `quiet` s pass with no
        output, or `limit` s pass in total."""
        out = []
        start = last = time.time()
        while True:
            chunk = self.ser.read(4096)
            now = time.time()
            if chunk:
                last = now
                self.buf += chunk
                while b"\n" in self.buf:
                    raw, self.buf = self.buf.split(b"\n", 1)
                    line = raw.decode("utf-8", "replace").rstrip("\r")
                    out.append((now - start, line))
                    if done and done(line):
                        return out
            if now - last > quiet or now - start > limit:
                return out

    def frame(self):
        self.send("F")
        lines = self.lines_until(lambda l: l.strip() == "FRAME END", 3.0, 10.0)
        rows = [l for _, l in lines if re.fullmatch(r"[0-9A-F]{%d}" % (ROW_BYTES * 2), l.strip())]
        if len(rows) != H:
            return None
        img = Image.new("1", (W, H))
        px = img.load()
        for y, row in enumerate(rows):
            data = bytes.fromhex(row.strip())
            for x in range(W):
                # GFXcanvas1 packs MSB first; 1 is white on this panel.
                px[x, y] = 1 if data[x // 8] & (0x80 >> (x % 8)) else 0
        return img

    def state(self):
        self.send("K")
        lines = self.lines_until(lambda l: l.startswith("[state]"), 1.0, 3.0)
        for _, l in lines:
            if l.startswith("[state]"):
                return l
        return ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="/tmp/ui_walk")
    ap.add_argument("--port", default=None)
    ap.add_argument("--quiet", type=float, default=1.6,
                    help="seconds of silence that end a step")
    ap.add_argument("--limit", type=float, default=30.0,
                    help="longest a single step may take")
    ap.add_argument("--start", type=int, default=0, help="number of the first frame")
    ap.add_argument("steps", nargs="+")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    dev = Device(args.port or find_port())

    for n, step in enumerate(args.steps, start=args.start):
        label, _, keys = step.partition("=")
        print(f"=== {n:02d} {label}  keys={keys!r}")
        if keys.startswith(":"):
            dev.send(keys[1:])
        elif keys:
            dev.send("K " + keys)
        if keys:
            for t, line in dev.lines_until(None, args.quiet, args.limit):
                if line.startswith(INTERESTING):
                    print(f"  {t:6.2f}s  {line}")
        st = dev.state()
        if st:
            print("  " + st)
        img = dev.frame()
        if img is None:
            print("  (no frame)")
            continue
        path = os.path.join(args.out, f"{n:02d}_{label}.png")
        img.convert("L").resize((W * 2, H * 2), Image.NEAREST).save(path)
        print("  saved " + path)


if __name__ == "__main__":
    sys.exit(main())
