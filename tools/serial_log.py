#!/usr/bin/env python3
"""Read the device serial log for a few seconds and print it."""
import sys
import time

import serial

port = sys.argv[1] if len(sys.argv) > 1 else "/dev/cu.usbmodem21401"
seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 20.0

with serial.Serial(port, 115200, timeout=1) as ser:
    ser.setDTR(False)
    ser.setRTS(True)
    time.sleep(0.1)
    ser.setRTS(False)
    ser.reset_input_buffer()

    deadline = time.time() + seconds
    while time.time() < deadline:
        line = ser.readline()
        if not line:
            continue
        try:
            text = line.decode("utf-8", "replace").rstrip()
        except Exception:
            continue
        if text:
            print(text, flush=True)
