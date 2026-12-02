#!/usr/bin/env bash
# Pack /fieldnote from a mounted SKY SD card into an AES-256 encrypted archive.
# Plaintext never lands in the public sky-memo repo — push only to a PRIVATE
# GitHub repo (see docs/SD卡备份.md).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${SD_BACKUP_DIR:-$ROOT/sd-backups}"
STAMP="$(date +%Y%m%d-%H%M%S)"
NAME="sky-fieldnote-${STAMP}.tar.gz.enc"

find_fieldnote() {
  if [[ -n "${SD_FIELDNOTE:-}" && -d "$SD_FIELDNOTE" ]]; then
    printf '%s\n' "$SD_FIELDNOTE"
    return 0
  fi
  local cand
  for cand in /Volumes/*/fieldnote /Volumes/*/*/fieldnote; do
    [[ -d "$cand" ]] || continue
    # Prefer a volume that already looks like SKY (meta/wav or catalog).
    if [[ -f "$cand/.catalog.idx" ]] || compgen -G "$cand/*/*.wav" >/dev/null 2>&1 \
      || compgen -G "$cand/*/*.meta.json" >/dev/null 2>&1 \
      || [[ -d "$cand/pending" || -d "$cand/calendar" || -d "$cand/notes" ]]; then
      printf '%s\n' "$cand"
      return 0
    fi
  done
  for cand in /Volumes/*/fieldnote; do
    [[ -d "$cand" ]] && { printf '%s\n' "$cand"; return 0; }
  done
  return 1
}

FIELDNOTE="$(find_fieldnote)" || {
  echo "未找到已挂载的 fieldnote 目录。" >&2
  echo "请插入 SD 卡并挂载后重试，或设置 SD_FIELDNOTE=/Volumes/某卷/fieldnote" >&2
  exit 1
}

PARENT="$(dirname "$FIELDNOTE")"
BASE="$(basename "$FIELDNOTE")"
mkdir -p "$OUT_DIR"
OUT="$OUT_DIR/$NAME"

echo "源目录: $FIELDNOTE"
echo "输出:   $OUT"
echo "将提示输入加密口令（只存在你本机记忆里；不要写进仓库）。"

# pbkdf2 + AES-256-CBC; passphrase prompted twice by openssl when -pass pass: omitted.
tar -C "$PARENT" -czf - "$BASE" | openssl enc -aes-256-cbc -pbkdf2 -salt -out "$OUT"

# Sidecar checksum (safe to commit next to the .enc in a private repo).
shasum -a 256 "$OUT" | awk '{print $1}' >"${OUT}.sha256"
echo "完成。体积: $(du -h "$OUT" | awk '{print $1}')"
echo "校验: ${OUT}.sha256"
echo
echo "下一步（私有仓，外人不可 clone）："
echo "  ./tools/sd_backup_push.sh"
echo "或手动把 $OUT 推到仅你可见的 GitHub private 仓库。"
