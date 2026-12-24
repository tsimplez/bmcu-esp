# Gitee Go 自动构建与发版

仓库通过 Gitee Go 流水线 `.workflow/release.yml` 自动编译 ESP32 固件并发布到 Gitee 发行版

## 触发规则

| 事件 | 动作 |
| --- | --- |
| 推送 `v*` 标签 | 校验 `src/version.h` 的 `FW_VERSION`，编译并创建或更新 Gitee 发行版 |

流水线只监听 `v*` 标签。普通 `main` 分支提交不会触发固件发布构建，避免把普通构建误当成发版

Gitee Release 使用 Gitee Go 内置发布插件，不需要配置个人访问令牌。构建产物会以固定文件名上传，版本号由 Release 标签表示

标签必须与 `FW_VERSION` 完全一致，例如 `FW_VERSION` 为 `26.12.18` 时使用标签 `v26.12.18`

发行版附件包含每个 ESP32 板型的应用固件 `.bin`、首次烧录完整镜像 `.factory.bin` 和 OTA 清单 `manifest.json`

## 一次性配置

1. 打开 Gitee 仓库，进入「流水线」并开通 Gitee Go
2. 在流水线列表确认已识别 `.workflow/release.yml`
   - 如果没有显示，选择「新建流水线 → 从 YAML 导入」并选择该文件
3. 确认流水线配置使用 `.workflow/release.yml` 中的 `release@gitee` 步骤
4. 推送一个 `v*` 标签，确认流水线收到 Tag Push 事件
5. 在构建日志开头确认输出了检测到的标签，再检查 Gitee 发行版和附件

## 发版流程

1. 修改 `src/version.h` 中的 `FW_VERSION`
2. 提交并推送到 Gitee 的 `main` 分支
3. 创建并推送与版本一致的标签到 Gitee 和 GitHub：

   ```bash
   git tag v26.12.18
   git push gitee v26.12.18
   git push origin v26.12.18
   ```

   如果 Gitee 远端名不是 `gitee`，把命令中的远端名替换为实际名称

流水线会自动更新已有标签的发行版；重跑时同名附件会先删除再重新上传，不需要手工清理

## 本地验证

```bash
# 只编译并打包，不发布
python scripts/build_release.py

# 按标签校验版本后编译打包
python scripts/build_release.py --tag v26.12.18

# 使用现有 dist 产物检查 Gitee 发布计划，不请求 API
python scripts/gitee_release.py --tag v26.12.18 --repo tsimplez/bmcu-esp --dry-run --skip-build

# 模拟标签流水线，未检测到标签时应失败
python scripts/gitee_release.py --require-tag --no-publish --skip-build
```

在 Gitee Go 中，脚本会从 `origin` 自动解析仓库地址；本地测试时 `origin` 指向 GitHub，因此用 `--repo` 指定 Gitee 仓库

## 排查

| 现象 | 处理 |
| --- | --- |
| 流水线未触发 | 确认 Gitee Go 已在仓库页面开通，并且 `.workflow/release.yml` 已导入 |
| 日志显示未检测到发布标签 | 检查构建是否由 `v*` Tag Push 触发，以及 Gitee Go 是否使用了最新的 `.workflow/release.yml` |
| Release 步骤失败 | 确认 Gitee Go 已识别 `release@gitee` 步骤，并检查附件路径与构建产物名称一致 |
| 标签版本与 `FW_VERSION` 不一致 | 修改 `src/version.h` 或改用匹配的标签 |
| PlatformIO 下载依赖失败 | 重跑流水线；检查 Gitee Go 构建日志中的网络错误 |
