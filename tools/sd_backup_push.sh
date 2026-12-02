#!/usr/bin/env bash
# Push encrypted SD backups to a PRIVATE GitHub repo (not sky-memo).
# Public open-source sky-memo stays free of personal notes; only your
# GitHub account (and collaborators you add) can clone the backup repo.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${SD_BACKUP_DIR:-$ROOT/sd-backups}"
# Default private repo name; override with SD_BACKUP_REPO=owner/name
REPO="${SD_BACKUP_REPO:-sunsky007007-tech/sky-memo-sd-backup}"
WORK="${SD_BACKUP_WORKDIR:-$ROOT/sd-backups/.repo}"

mkdir -p "$OUT_DIR"
shopt -s nullglob
ENC_FILES=("$OUT_DIR"/sky-fieldnote-*.tar.gz.enc)
if [[ ${#ENC_FILES[@]} -eq 0 ]]; then
  echo "没有可推送的加密包。先运行: ./tools/sd_backup.sh" >&2
  exit 1
fi

if ! command -v gh >/dev/null 2>&1; then
  echo "需要 GitHub CLI (gh)。或手动新建私有仓后把 remote 配好。" >&2
  exit 1
fi

# Ensure private repo exists (idempotent).
if ! gh repo view "$REPO" >/dev/null 2>&1; then
  echo "创建私有仓库 $REPO …"
  gh repo create "$REPO" --private --description "SKY SD fieldnote encrypted backups (private)"
fi

VIS="$(gh repo view "$REPO" --json isPrivate -q .isPrivate 2>/dev/null || echo "")"
if [[ "$VIS" != "true" ]]; then
  echo "拒绝推送：$REPO 不是 private。请先在 GitHub 设为 Private。" >&2
  exit 1
fi

URL="https://github.com/${REPO}.git"
if [[ ! -d "$WORK/.git" ]]; then
  rm -rf "$WORK"
  git clone "$URL" "$WORK"
else
  git -C "$WORK" fetch origin
  git -C "$WORK" checkout main 2>/dev/null || git -C "$WORK" checkout -B main
  git -C "$WORK" pull --ff-only origin main 2>/dev/null || true
fi

# Keep only encrypted blobs + checksums + a short README in the private repo.
mkdir -p "$WORK/archives"
cp -f "$OUT_DIR"/sky-fieldnote-*.tar.gz.enc "$WORK/archives/" 2>/dev/null || true
cp -f "$OUT_DIR"/sky-fieldnote-*.tar.gz.enc.sha256 "$WORK/archives/" 2>/dev/null || true

cat >"$WORK/README.md" <<'EOF'
# SKY SD backups (private)

Encrypted `/fieldnote` archives for personal restore only.

- Files: `archives/sky-fieldnote-*.tar.gz.enc`
- Decrypt / restore with the tools in the public [sky-memo](https://github.com/sunsky007007-tech/sky-memo) repo:
  `./tools/sd_restore.sh archives/sky-fieldnote-….tar.gz.enc`
- Passphrase is **not** stored here. Without it the archive is useless.
EOF

# Never track plaintext.
cat >"$WORK/.gitignore" <<'EOF'
*.tar.gz
*.wav
*.txt
*.json
fieldnote/
**/fieldnote/
.DS_Store
EOF

git -C "$WORK" add -A
if git -C "$WORK" diff --cached --quiet; then
  echo "私有仓已是最新，无需推送。"
  exit 0
fi

git -C "$WORK" commit -m "Add encrypted fieldnote backup $(date +%Y-%m-%d)."
git -C "$WORK" push -u origin HEAD:main
echo "已推到私有仓: https://github.com/${REPO}"
echo "公开的 sky-memo 不会包含这些文件；未授权账号无法 clone 此仓。"
