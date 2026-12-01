#!/usr/bin/env python3
"""Removes the test notes that device_filing_run.py filed on the card.

Uses the device's own web delete (GET /forget), so the in-RAM index is rebuilt
the same way a user deletion would be. Only bases listed in the results JSON
(or given with --base) are touched; the user's real notes are never matched.

Needs the access token: run `T` on the serial console, or read it from Settings.

Usage:
  python3 tools/device_filing_cleanup.py --token XXXX --results /tmp/dev_all.json
  python3 tools/device_filing_cleanup.py --token XXXX --base calendar083:calendar
"""
import argparse
import json
import re
import sys
import urllib.error
import urllib.error
import urllib.parse
import urllib.request

KEY_OF_FOLDER = {"calendar": "calendar", "todos": "todo", "notes": "note"}


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def forget(host, token, base, kind_key):
    # /forget answers 303 to "/". Following that rebuilds the whole root HTML
    # (hundreds of notes) and can hang for minutes; we only need the delete.
    q = urllib.parse.urlencode({"f": base, "k": kind_key, "t": token})
    opener = urllib.request.build_opener(_NoRedirect)
    try:
        with opener.open(f"http://{host}/forget?{q}", timeout=30) as r:
            return r.status
    except urllib.error.HTTPError as e:
        if e.code in (301, 302, 303, 307, 308):
            return e.code
        raise


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.3.180")
    ap.add_argument("--token", required=True)
    ap.add_argument("--results", action="append", default=[])
    ap.add_argument("--base", action="append", default=[],
                    help="base:kind, e.g. calendar083:calendar")
    a = ap.parse_args()
    targets = {}
    for path in a.results:
        for rec in json.load(open(path, encoding="utf-8")):
            if rec.get("base") and rec.get("folder"):
                targets[rec["base"]] = KEY_OF_FOLDER[rec["folder"]]
    for spec in a.base:
        base, _, kind = spec.partition(":")
        targets[base] = kind or "calendar"
    if not targets:
        sys.exit("nothing to delete")
    bad = 0
    for base, kind in sorted(targets.items()):
        try:
            st = forget(a.host, a.token, base, kind)
            print(f"forget {base} ({kind}) -> HTTP {st}")
        except Exception as e:  # noqa: BLE001
            bad += 1
            print(f"forget {base} ({kind}) FAILED: {e}")
    print(f"done, {len(targets) - bad}/{len(targets)} requested")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
