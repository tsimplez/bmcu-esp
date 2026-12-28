# Gitee Go 固件发布

将 `src/version.h` 的 `FW_VERSION` 和代码一起提交，先推送到 Gitee 的 `main`，再推送同一提交的 `vYY.MM.DD[.修订号]` 标签。标签去掉 `v` 后必须与固件版本完全一致

`.workflow/release.yml` 只接受 `v` 开头的标签。构建任务并行预取依赖并校验 SHA256，未完成的下载由 PlatformIO 接手。构建机不上传整个工具链缓存

Gitee 原生发布插件从暂存产物根目录读取以下文件，无需配置个人令牌

| 板型 | 网页 OTA | 首次烧录 |
|---|---|---|
| 合宙 ESP32-C3 | `esp32c3_air.bin` | `esp32c3_air.factory.bin` |
| ESP32-S3 | `esp32s3.bin` | `esp32s3.factory.bin` |

发布后检查四个固件及 `manifest.json` 均可下载，清单中的文件名、版本、大小和 MD5 应与对应 OTA 固件一致。若仅上传失败，在构建详情中重跑发布任务即可
