#!/usr/bin/env python3
"""Watch the Huawei router for a reboot.

A MAC blacklist on this model lives in the wireless driver's memory, so a power
cycle is the cheapest way to clear it. UpTime is the one field that proves it:
it drops back to a few seconds when the box comes up again.

Baseline recorded before the reboot: 2822288 s (~32.7 days).
"""
import json
import sys
import time
import urllib.request

BASE = "http://192.168.3.1/api/system/deviceinfo"
BASELINE = 2822288


def uptime(timeout=4):
    try:
        with urllib.request.urlopen(BASE, timeout=timeout) as r:
            d = json.loads(r.read().decode())
            return d.get("UpTime")
    except Exception:
        return None


print(f"baseline UpTime: {BASELINE} s")
print("watching for a power cycle (Ctrl-C to stop)...")

seen_down = False
deadline = time.time() + 600
last = None

while time.time() < deadline:
    u = uptime()
    now = time.strftime("%H:%M:%S")

    if u is None:
        if not seen_down:
            print(f"[{now}] router unreachable -- likely powering down")
            seen_down = True
    else:
        if u < BASELINE:
            mins = u / 60
            print(f"[{now}] rebooted: UpTime={u} s ({mins:.1f} min)")
            print("RESULT: router restarted, the blacklist is gone")
            sys.exit(0)
        if last != u:
            print(f"[{now}] up {u} s (no reboot yet)")
            last = u
        elif seen_down:
            print(f"[{now}] back up, UpTime={u} s -- if this is above the baseline "
                  f"the box never lost power")
            seen_down = False

    time.sleep(3)

print("RESULT: no reboot detected within the watch window")
sys.exit(1)
