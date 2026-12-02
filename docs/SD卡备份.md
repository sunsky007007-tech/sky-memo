# SD 卡备份（仅本人可恢复）

## 为什么不能塞进公开的 sky-memo

`sky-memo` 若开源，仓库里**每一个文件**别人都能下载。GitHub **不能**在公开仓里对某一个目录单独设「仅作者可下」。

因此个人笔记（WAV / 转写 / `.meta.json`）必须与源码仓分离，采用：

| 层 | 作用 |
|---|---|
| **私有 GitHub 仓库** | 访问控制：只有你的账号（及你邀请的人）能 clone / 下载 |
| **AES 加密包** | 即使私有仓泄露或误改公开，没有口令也无法解出笔记 |

公开仓只保留备份**脚本**；加密后的数据只进私有仓。

## 推荐仓库分工

| 仓库 | 可见性 | 内容 |
|---|---|---|
| `sunsky007007-tech/sky-memo` | 可 Public | 固件与文档、本目录所述工具 |
| `sunsky007007-tech/sky-memo-sd-backup` | **必须 Private** | `archives/*.tar.gz.enc` 与校验和 |

## 备份（卡插在电脑上）

```bash
# 1) 加密打包 → 本机 sd-backups/（已在 sky-memo 的 .gitignore 中）
./tools/sd_backup.sh

# 2) 推到私有仓（需 gh 已登录；仓不存在会自动 --private 创建）
./tools/sd_backup_push.sh
```

可选环境变量：

- `SD_FIELDNOTE`：手动指定 `/Volumes/…/fieldnote`
- `SD_BACKUP_REPO`：默认 `sunsky007007-tech/sky-memo-sd-backup`
- `SD_BACKUP_DIR`：本地加密包目录，默认 `./sd-backups`

口令只在你脑中（或密码管理器）；**不要**写进任何 git 仓库、README 或 issue。

## 恢复

```bash
# 从私有仓拉下（仅你的账号能成功）
gh repo clone sunsky007007-tech/sky-memo-sd-backup

# 插入空卡或目标卡，解密写出 fieldnote/
./tools/sd_restore.sh /path/to/sky-fieldnote-….tar.gz.enc
# 或指定挂载点父目录：
./tools/sd_restore.sh ./archives/sky-fieldnote-….tar.gz.enc /Volumes/YOUR_SD
```

若目标上已有 `fieldnote/`，脚本会先改名为 `fieldnote.bak-时间戳`。

## 他人能拿到什么

- 打开 **sky-memo**：只能看到脚本与说明，**没有**你的录音与笔记。
- 未授权账号访问 **sky-memo-sd-backup**：GitHub 返回 404 / 无权限，无法下载。
- 即便拿到 `.enc` 文件：没有备份时设的口令，无法解压还原到 SD。
