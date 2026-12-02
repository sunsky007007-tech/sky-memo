#!/usr/bin/env bash
# Pull /fieldnote from a SKY device over Wi-Fi (SD stays in the ESP32).
# Requires firmware with GET /backup/manifest and /backup/file (token gated).
# Then optionally encrypt + push to the private backup repo.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${SD_BACKUP_DIR:-$ROOT/sd-backups}"
FIELDNOTE_OUT="${SD_FIELDNOTE_OUT:-$OUT_DIR/fieldnote}"

HOST="${SKY_HOST:-${1:-}}"
TOKEN="${SKY_TOKEN:-${2:-}}"

if [[ -z "$HOST" || -z "$TOKEN" ]]; then
  echo "用法:" >&2
  echo "  SKY_HOST=192.168.x.x SKY_TOKEN=<Settings屏上的令牌> $0" >&2
  echo "  或: $0 <设备IP> <令牌>" >&2
  echo "电脑需与设备同一局域网（或连着 FieldNote 热点时用 192.168.4.1）。" >&2
  exit 1
fi

HOST="${HOST#http://}"
HOST="${HOST%%/*}"

BASE="http://${HOST}"
COOKIE="fn_token=${TOKEN}"
# First hit with ?t= so the device also accepts cookie-less clients consistently.
MANIFEST_URL="${BASE}/backup/manifest?t=${TOKEN}"

echo "设备: $BASE"
echo "拉取清单…"
TMP="$(mktemp)"
HTTP_CODE="$(curl -sS -o "$TMP" -w '%{http_code}' -H "Cookie: ${COOKIE}" "$MANIFEST_URL" || true)"
if [[ "$HTTP_CODE" != "200" ]]; then
  echo "清单失败 HTTP $HTTP_CODE。请确认：固件已含 /backup/*、IP/令牌正确、同一 Wi-Fi。" >&2
  head -c 200 "$TMP" >&2 || true
  echo >&2
  rm -f "$TMP"
  exit 1
fi

LIST="$OUT_DIR/.manifest.$$"
mkdir -p "$OUT_DIR"
grep -v '^$' "$TMP" >"$LIST" || true
rm -f "$TMP"
TOTAL="$(wc -l <"$LIST" | tr -d ' ')"
if [[ -z "$TOTAL" || "$TOTAL" -eq 0 ]]; then
  echo "清单为空（卡上 /fieldnote 没有文件？）。" >&2
  rm -f "$LIST"
  exit 1
fi

echo "共 $TOTAL 个文件 → $FIELDNOTE_OUT"
rm -rf "$FIELDNOTE_OUT"
mkdir -p "$FIELDNOTE_OUT"

i=0
while IFS= read -r rel || [[ -n "$rel" ]]; do
  [[ -z "$rel" ]] && continue
  i=$((i + 1))
  dest="$FIELDNOTE_OUT/$rel"
  mkdir -p "$(dirname "$dest")"
  echo "[$i/$TOTAL] $rel"
  enc_rel="$(python3 -c "import urllib.parse,sys; print(urllib.parse.quote(sys.argv[1], safe='/'))" "$rel")"
  curl -sS -f -H "Cookie: ${COOKIE}" \
    -o "$dest" \
    "${BASE}/backup/file?t=${TOKEN}&p=${enc_rel}"
done <"$LIST"
rm -f "$LIST"
echo
echo "已拉到本机: $FIELDNOTE_OUT"
echo "加密打包:"
echo "  SD_FIELDNOTE=$FIELDNOTE_OUT ./tools/sd_backup.sh"
echo "推到私有仓:"
echo "  ./tools/sd_backup_push.sh"

if [[ "${SD_PULL_ENCRYPT:-1}" == "1" ]]; then
  echo
  echo "继续加密…"
  SD_FIELDNOTE="$FIELDNOTE_OUT" "$ROOT/tools/sd_backup.sh"
fi
