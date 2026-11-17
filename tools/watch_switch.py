#!/usr/bin/env python3
"""Watch a network switch end to end.

Prints the profile being tried, the association, the address, and any reason
code, so the BOOT gesture's behaviour can be judged without looking at the panel.
"""
import sys
import time

import serial

PORT = "/dev/cu.usbmodem21401"
seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 45.0

KEYS = ("switching", "profile", "trying", "associated", "got ip",
        "disconnected", "switch complete", "reconnecting")

with serial.Serial(PORT, 115200, timeout=1) as ser:
    ser.reset_input_buffer()
    t0 = time.time()
    end = t0 + seconds
    while time.time() < end:
        line = ser.readline()
        if not line:
            continue
        text = line.decode("utf-8", "replace").rstrip()
        if text and any(k in text for k in KEYS):
            print(f"{time.time() - t0:6.1f}s  {text}", flush=True)
