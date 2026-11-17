#!/usr/bin/env python3
"""Small serial helper: send a line, print whatever comes back.

Usage: pio_cmd.py <command> [settle-seconds]
"""
import sys
import time

import serial

cmd = sys.argv[1] if len(sys.argv) > 1 else "l"
settle = float(sys.argv[2]) if len(sys.argv) > 2 else 2.5

with serial.Serial("/dev/cu.usbmodem21401", 115200, timeout=1) as ser:
    time.sleep(0.4)
    ser.reset_input_buffer()
    time.sleep(0.6)
    ser.write((cmd + "\n").encode())
    time.sleep(settle)
    data = ser.read(200000)
    sys.stdout.write(data.decode("utf-8", "replace"))
