#!/usr/bin/env bash
# Decrypt a sky-fieldnote-*.tar.gz.enc archive onto a mounted SD card.
set -euo pipefail

ENC="${1:-}"
if [[ -z "$ENC" || ! -f "$ENC" ]]; then
  echo "用法: $0 <sky-fieldnote-….tar.gz.enc> [目标父目录]" >&2
  echo "  目标父目录默认自动找已挂载 SD 上可写的卷；解压后得到 …/fieldnote/" >&2
  exit 1
fi

find_volume_parent() {
  if [[ -n "${SD_RESTORE_PARENT:-}" && -d "$SD_RESTORE_PARENT" ]]; then
    printf '%s\n' "$SD_RESTORE_PARENT"
    return 0
  fi
  local vol
  for vol in /Volumes/*; do
    [[ -d "$vol" && -w "$vol" ]] || continue
    # Skip system-ish volumes.
    case "$(basename "$vol")" in
      Macintosh\ HD|Recovery|FlClash|TRAE*) continue ;;
    esac
    printf '%s\n' "$vol"
    return 0
  done
  return 1
}

PARENT="${2:-}"
if [[ -z "$PARENT" ]]; then
  PARENT="$(find_volume_parent)" || {
    echo "未找到可写的 SD 挂载点。请插入卡，或传入目标父目录（解压出 fieldnote/）。" >&2
    exit 1
  }
fi

if [[ -f "${ENC}.sha256" ]]; then
  echo "校验 SHA-256…"
  echo "$(cat "${ENC}.sha256")  $ENC" | shasum -a 256 -c -
fi

if [[ -e "$PARENT/fieldnote" ]]; then
  BAK="$PARENT/fieldnote.bak-$(date +%Y%m%d-%H%M%S)"
  echo "已有 fieldnote，先挪到: $BAK"
  mv "$PARENT/fieldnote" "$BAK"
fi

echo "解密到: $PARENT/fieldnote"
openssl enc -d -aes-256-cbc -pbkdf2 -in "$ENC" | tar -C "$PARENT" -xzf -
echo "完成。请安全弹出 SD 后插回设备。"
