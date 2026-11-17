#!/usr/bin/env python3
"""Watch the serial log for a while, printing lines as they arrive.

Used to observe a recording run end to end: the boot banner, then the
[stage] / [asr] / [llm] progress lines and any error text.
"""
import sys
import time

import serial

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 90.0

with serial.Serial("/dev/cu.usbmodem21401", 115200, timeout=1) as ser:
    ser.reset_input_buffer()
    deadline = time.time() + seconds
    while time.time() < deadline:
        line = ser.readline()
        if not line:
            continue
        text = line.decode("utf-8", "replace").rstrip()
        if text:
            print(text, flush=True)
