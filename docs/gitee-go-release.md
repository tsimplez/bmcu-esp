# Gitee Go 固件发布

仓库启用 Gitee Go 后，`.workflow/release.yml` 监听以 `v` 开头的标签，使用原生 `release@gitee` 插件，无需个人令牌

先提交代码和 `src/version.h` 中的 `FW_VERSION`，推送分支后再单独推送带注释的标签。标签去掉 `v` 后必须与版本完全一致，格式为 `YY.MM.DD` 或 `YY.MM.DD.修订号`

```powershell
git push gitee main
git tag -a v27.01.02 -m "BMCU-ESP v27.01.02"
git push gitee refs/tags/v27.01.02
```

如果轻量标签没有触发，在 [Gitee Go](https://gitee.com/tsimplez/bmcu-esp/gitee_go) 切换到「标签」，选择对应版本，点击「运行」

流水线复用 GitHub 的 `scripts/build_release.py` 和 `scripts/release_body.md`，将固件复制到工作区根目录暂存，更新随附的 `manifest.json` 中的相对路径，保留 `dist/` 原件

| 板型 | 网页 OTA | 首次烧录 |
|---|---|---|
| 合宙 ESP32-C3 | `esp32c3_air.bin` | `esp32c3_air.factory.bin` |
| ESP32-S3 | `esp32s3.bin` | `esp32s3.factory.bin` |

在 [构建历史](https://gitee.com/tsimplez/bmcu-esp/gitee_go/pipelines?tab=history) 查看构建、发布和附件检查结果。若仅上传失败，可重跑发布任务。切到对应标签后用 `python scripts/gitee_release.py verify v27.01.02` 复查 [发行版](https://gitee.com/tsimplez/bmcu-esp/releases) 的四个固件和清单
