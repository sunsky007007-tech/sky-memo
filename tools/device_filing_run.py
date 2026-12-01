#!/usr/bin/env python3
"""Runs docs/归档测试用例.md scenarios through the real device pipeline over serial.

For each case:
  1. wfile fxNNN.wav / .txt / .meta.json   (transcript = the spoken sentence,
                                             meta.created = the recording day)
  2. r fxNNN                                (LLM filing on the device, skips ASR)
  3. c <box>/<newbase>.meta.json            (read back what the device stored)
Then the same structural and per-case checks as tools/test_filing_cases.py run on
the stored meta, so a device-side difference (parsing, storage) shows up as a fail.

Writes test files to the card under the fx prefix. They are NOT deleted here:
run tools/device_filing_cleanup.py afterwards (the results JSON lists the bases).

Usage:
  python3 tools/device_filing_run.py [--only 1,2,3] [--out /tmp/device_filing.json]
"""
import argparse
import json
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from device_serial import Console  # noqa: E402
import test_filing_cases as T  # noqa: E402

PREFIX = "fx"


def wfile(con, name, body, tries=3):
    for attempt in range(tries):
        con.drain(0.2)
        con.send(f"wfile {name}")
        ok, _ = con.wait_for(r"send one line", 15)
        if not ok:
            time.sleep(1.0)
            continue
        con.send(body)
        ok, ack = con.wait_for(r"wrote \d+ bytes -> \S+", 20)
        if ok:
            return True, ack
        time.sleep(1.0)
    return False, f"wfile {name} failed after {tries}"


def run_case(con, n, text, created):
    stem = f"{PREFIX}{n:03d}"
    rec = {"n": n, "text": text, "created": created, "stem": stem}
    for ext, body in ((".wav", "fx test placeholder"), (".txt", text),
                      (".meta.json", json.dumps({"created": created}, ensure_ascii=False))):
        ok, msg = wfile(con, stem + ext, body)
        if not ok:
            rec["error"] = msg
            return rec
    con.drain(0.3)
    con.send(f"r {stem}")
    ok, text_out = con.wait_for(r"\[reprocess\] %s rc=-?\d+[^\n]*" % stem, 180)
    if not ok:
        rec["error"] = "reprocess timeout"
        return rec
    rec["reprocess"] = text_out.strip().splitlines()[-1]
    m = re.search(r"\[reprocess\] %s -> (\w+)/(\w+)" % stem, text_out)
    if not m:
        m2 = re.search(r"\[reprocess\] %s stays in (\w+)/" % stem, text_out)
        if not m2:
            rec["error"] = "no filed path in reprocess output"
            return rec
        folder, base = m2.group(1), stem
    else:
        folder, base = m.group(1), m.group(2)
    rec["folder"], rec["base"] = folder, base
    llm = re.search(r"\[llm\][^\n]*", text_out)
    rec["llm"] = llm.group(0) if llm else ""
    time.sleep(0.4)
    con.drain(0.2)
    con.send(f"c {folder}/{base}.meta.json")
    ok, dump = con.wait_for(r"--- end ---", 20)
    if not ok:
        rec["error"] = "meta dump timeout"
        return rec
    body = dump.split("\n", 1)[1] if "\n" in dump else dump
    body = body.rsplit("--- end ---", 1)[0].strip()
    # The dump header "--- path (N bytes) ---" may precede the JSON.
    if body.startswith("---"):
        body = body.split("\n", 1)[1] if "\n" in body else body
    rec["meta_raw"] = body
    try:
        rec["meta"] = json.loads(body)
    except json.JSONDecodeError as e:
        rec["error"] = f"meta json: {e}"
    return rec


def check(rec):
    if "meta" not in rec:
        return [rec.get("error", "no meta")]
    o = dict(rec["meta"])
    o.pop("created", None)
    _, _, check_fn = T.CASES[rec["n"]]
    try:
        return T.structure(rec["n"], o) + check_fn(o)
    except Exception as e:  # noqa: BLE001
        return [f"check error {e!r}"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    ap.add_argument("--out", default="/tmp/device_filing.json")
    a = ap.parse_args()
    ids = [int(x) for x in a.only.split(",") if x] or sorted(T.CASES)
    con = Console()
    con.drain(1)
    results = []
    t0 = time.time()
    try:
        for n in ids:
            text, created, _ = T.CASES[n]
            t1 = time.time()
            rec = run_case(con, n, text, created)
            rec["fails"] = check(rec)
            rec["secs"] = round(time.time() - t1, 1)
            results.append(rec)
            status = "PASS" if not rec["fails"] else "FAIL"
            print(f"{status} #{n:>2} {rec.get('folder', '?')}/{rec.get('base', '?')} "
                  f"{rec['secs']}s  {text}", flush=True)
            for f in rec["fails"]:
                print(f"       - {f}", flush=True)
            with open(a.out, "w", encoding="utf-8") as fh:
                json.dump(results, fh, ensure_ascii=False, indent=1)
    finally:
        con.close()
    bad = [r for r in results if r["fails"]]
    print(f"\n完成 {len(results)} 条，未通过 {len(bad)}，用时 {time.time() - t0:.0f}s")
    print(f"结果: {a.out}")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
