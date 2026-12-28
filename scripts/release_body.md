## 固件选择

按板型选文件名前缀，例如 ESP32-S3 用 `esp32s3`，合宙 ESP32-C3 经典款 / 简约款用 `esp32c3_air`

- 首次烧录选择以 `.factory.bin` 结尾的完整镜像
- 网页 OTA 更新选择不含 `.factory` 的 `.bin` 文件

## 烧录步骤

1. 在下方附件（Assets）中下载对应的固件；首次烧录选择 `.factory.bin` 完整镜像，后续 OTA 更新选择普通 `.bin`
2. 使用 Type-C 数据线将 ESP32 连接到电脑
3. 打开 [在线烧录网站](https://web.esphome.io)
4. 点击连接 → 在左上角选择串行端口 → 点击安装（在“准备首次使用(这个首次使用可以用来判断esp32是否正常)”旁边~） → 选择下载好的固件并完成安装
5. 最后连接 ESP32 的 Wi-Fi（`BMCU_xxxxxx`），访问 [192.168.4.1](http://192.168.4.1) 或 [http://bmcu.local](http://bmcu.local)
