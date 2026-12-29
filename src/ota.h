#pragma once

#if defined(ARDUINO_ARCH_ESP32)

class WebServer;

// 查询后台版本检查是否仍占用 OTA 清单缓存
bool ota_check_running();
// 注册 OTA 设置、检查、在线更新与本地升级路由
void ota_register_routes(WebServer &server);

#endif
