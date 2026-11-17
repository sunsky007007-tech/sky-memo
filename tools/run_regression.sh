#!/usr/bin/env bash
# Host-side regression suite for SKY.
# Runs every test/test_*.cpp and the offline layout checkers (no device needed).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${TMPDIR:-/tmp}/sky_regression"
mkdir -p "$OUT"

pass=0
fail=0
skip=0

echo "== host unit tests =="
for t in "$ROOT"/test/test_*.cpp; do
  name="$(basename "$t" .cpp)"
  bin="$OUT/$name"
  if ! g++ -std=c++17 -I "$ROOT/include" -o "$bin" "$t" >"$OUT/$name.build" 2>&1; then
    echo "FAIL  $name (build)"
    tail -20 "$OUT/$name.build"
    fail=$((fail + 1))
    continue
  fi
  if "$bin" >"$OUT/$name.run" 2>&1; then
    echo "PASS  $name"
    pass=$((pass + 1))
  else
    echo "FAIL  $name (runtime)"
    tail -30 "$OUT/$name.run"
    fail=$((fail + 1))
  fi
done

echo
echo "== layout checkers (offline) =="
for p in \
  check_ask_layout.py \
  check_home_layout.py \
  check_settings_layout.py \
  check_layout.py \
  check_text_width.py
do
  script="$ROOT/tools/$p"
  if [[ ! -f "$script" ]]; then
    echo "SKIP  $p (missing)"
    skip=$((skip + 1))
    continue
  fi
  if python3 "$script" >"$OUT/$p.out" 2>&1; then
    echo "PASS  $p"
    pass=$((pass + 1))
  else
    echo "FAIL  $p"
    tail -20 "$OUT/$p.out"
    fail=$((fail + 1))
  fi
done

echo
echo "=== summary: pass=$pass fail=$fail skip=$skip ==="
[[ "$fail" -eq 0 ]]
