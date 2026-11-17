#!/usr/bin/env python3
"""Check the three-section Settings layout.

Sections: WI-FI, HOTSPOT, CARD, then the gesture list. Each opens with a title
and closes with a rule. The whole stack must fit in 200 px, so this recomputes
the y cursor exactly as ui.cpp advances it and reports any overflow.
"""
import sys

W = H = 200


def layout(wifi="online", portal=True, card=True, note=None):
    """Mirror of the cursor arithmetic in ui.cpp. Returns (rows, final_y)."""
    rows = []
    y = 36

    # --- WI-FI ---
    rows.append((y, "WI-FI (ssid)", "title"))
    y += 12
    if wifi == "online":
        rows.append((y, "(ip)", "bold"))
        y += 12
        rows.append((y, "token <16 hex>", "text"))
        y += 11
        rows.append((y, "?t= in the URL", "text"))
        y += 10
    elif wifi == "setup":
        # Setup portal on a device with no saved network: token and the AP address,
        # which is the only way the user can reach the page.
        rows.append((y, "token <16 hex>", "text"))
        y += 11
        rows.append((y, "192.168.4.1/?t=", "text"))
        y += 10
    elif wifi == "connecting":
        rows.append((y, note or "Connecting to X", "text"))
        y += 13
        rows.append((y, "Connecting...", "text"))
        y += 11
    else:
        rows.append((y, "not connected", "text"))
        y += 13
        rows.append((y, "BOOT switches network", "text"))
        y += 11
    rows.append((y, "", "rule"))
    y += 14

    # --- HOTSPOT ---
    rows.append((y, "HOTSPOT", "title"))
    y += 12
    if portal:
        rows.append((y, "FieldNote / fieldnote", "text"))
        y += 11
        rows.append((y, "192.168.4.1", "text"))
        y += 11
    else:
        rows.append((y, "PWR starts it", "text"))
        y += 11
    rows.append((y, "", "rule"))
    y += 14

    # --- CARD ---
    rows.append((y, "CARD", "title"))
    y += 12

    # --- gestures ---
    rows.append((y, "", "rule"))
    y += 14
    rows.append((y, "PWR   stop hotspot", "text"))
    y += 12
    rows.append((y, "BOOT  next Wi-Fi", "text"))
    y += 12
    rows.append((y, "hold BOOT  back", "text"))
    return rows, y


def check(label, **kw):
    rows, last = layout(**kw)
    problems = 0
    over = last > H - 2
    if over:
        problems += 1
    # Vertical collisions between consecutive non-rule rows.
    prev = None
    for y, text, kind in rows:
        if kind == "rule":
            prev = None
            continue
        if prev is not None:
            py, pkind = prev
            gap = 7 if pkind == "text" else 11
            if y - py < gap:
                print(f"  TIGHT: {text!r} only {y - py}px below previous row")
                problems += 1
        prev = (y, kind)

    status = "ok" if problems == 0 else f"{problems} problem(s)"
    print(f"{label:34} last baseline {last:3}  {status}")
    return problems


def main():
    total = 0
    total += check("online + hotspot, card ok", wifi="online", portal=True)
    total += check("online, no hotspot", wifi="online", portal=False)
    total += check("connecting + hotspot", wifi="connecting", portal=True)
    total += check("offline + no hotspot", wifi="offline", portal=False)
    total += check("offline + setup portal", wifi="setup", portal=True)
    print("\n" + ("settings layout ok" if total == 0
                  else f"{total} problem(s) -- trim spacing"))
    return 0 if total == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
