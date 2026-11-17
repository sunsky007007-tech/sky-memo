#!/usr/bin/env python3
"""Watch the portal lifecycle in the serial log.

Prints only the lines that matter for the auto-close test: when the AP comes up,
any HTTP activity, station transitions, and when it shuts down again. Timestamps
every line so the idle period can be checked against the configured timeout.
"""
import sys
import time

import serial

PORT = "/dev/cu.usbmodem21401"
seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 400.0

KEYS = ("portal", "wifi]", "got ip", "station", "idle", "AP ")

with serial.Serial(PORT, 115200, timeout=1) as ser:
    ser.reset_input_buffer()
    t0 = time.time()
    deadline = t0 + seconds
    while time.time() < deadline:
        line = ser.readline()
        if not line:
            continue
        text = line.decode("utf-8", "replace").rstrip()
        if not text:
            continue
        if any(k in text for k in KEYS):
            print(f"{time.time() - t0:7.1f}s  {text}", flush=True)
