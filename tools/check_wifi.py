#!/usr/bin/env python3
"""Ask the device what Wi-Fi credentials it is actually using.

A password mismatch is invisible from the boot log alone: all you see is
"reconnecting". This prints the stored SSID and password length so a typo or a
stale NVS entry can be ruled in or out.
"""
import re
import time

import serial

with serial.Serial("/dev/cu.usbmodem21401", 115200, timeout=1) as ser:
    time.sleep(0.4)
    ser.reset_input_buffer()
    time.sleep(0.6)
    ser.write(b"i\n")
    time.sleep(3)
    out = ser.read(8000).decode("utf-8", "replace")
    print(out)
