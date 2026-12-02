# SD 卡备份（仅本人可恢复）

日常用法：**卡留在 ESP32 里**，电脑与设备同一 Wi-Fi，用令牌经网页接口把 `/fieldnote` 拉到本机，再加密推到**私有** GitHub 仓。不必拆卡。

## 为什么不能塞进公开的 sky-memo

`sky-memo` 若开源，仓库里每个文件别人都能下。GitHub **不能**在公开仓里对某一个目录单独设「仅作者可下」。

| 层 | 作用 |
|---|---|
| **私有 GitHub 仓库** | 只有你的账号能 clone / 下载 |
| **AES 加密包** | 即使文件泄露，没有口令也无法解出笔记 |

公开仓只保留脚本；数据只进私有仓。

## 仓库分工

| 仓库 | 可见性 | 内容 |
|---|---|---|
| `sunsky007007-tech/sky-memo` | 可 Public | 固件、文档、备份工具 |
| `sunsky007007-tech/sky-memo-sd-backup` | **必须 Private** | `archives/*.tar.gz.enc` |

## 前提

1. 设备已刷含 `/backup/manifest`、`/backup/file` 的固件（本仓库当前 `main`）
2. 设备已联网，Settings 屏能看到 **IP** 与 **访问令牌**
3. 电脑与设备同一局域网（或临时连 `FieldNote` 热点，IP=`192.168.4.1`）
4. 本机已装 `curl`、`openssl`；推私有仓还需 `gh` 登录（`gh auth refresh -h github.com`）

## 备份（卡在板子上）

```bash
# 从设备拉取 → 本机 sd-backups/fieldnote/ → 交互输入口令加密
SKY_HOST=192.168.x.x SKY_TOKEN='<Settings令牌>' ./tools/sd_pull_from_device.sh

# 推到私有仓（外人不可 clone）
./tools/sd_backup_push.sh
```

只想拉文件、稍后加密：`SD_PULL_ENCRYPT=0 SKY_HOST=… SKY_TOKEN=… ./tools/sd_pull_from_device.sh`

可选环境变量：`SD_BACKUP_DIR`、`SD_BACKUP_REPO`（默认 `sunsky007007-tech/sky-memo-sd-backup`）。

口令只放在密码管理器里，**不要**写进任何 git 仓库。

## 若卡已插在读卡器上

```bash
SD_FIELDNOTE=/Volumes/某卷/fieldnote ./tools/sd_backup.sh
./tools/sd_backup_push.sh
```

## 恢复

解密结果是完整的 `fieldnote/` 目录树。

- **卡在读卡器**：`./tools/sd_restore.sh archives/sky-fieldnote-….tar.gz.enc /Volumes/YOUR_SD`
- **卡在板子上**：先解到临时目录，再逐文件经网页上传——当前固件**没有**整包写回接口；整卡恢复仍建议读卡器写入，或拆卡拷贝 `fieldnote/`。

```bash
gh repo clone sunsky007007-tech/sky-memo-sd-backup
./tools/sd_restore.sh ./archives/sky-fieldnote-….tar.gz.enc /path/to/parent
```

若目标已有 `fieldnote/`，脚本会先改名为 `fieldnote.bak-时间戳`。

## 他人能拿到什么

- 打开 **sky-memo**：只有脚本与说明，没有你的录音与笔记。
- 未授权访问 **sky-memo-sd-backup**：无法下载。
- 即便拿到 `.enc`：没有口令无法还原。
