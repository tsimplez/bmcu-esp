#pragma once

#if defined(ARDUINO_ARCH_ESP32)

#include <ArduinoJson.h>

class WebServer;
struct FanPrintSample;

// 读取独立存储的 HA 配置，在建立网络连接前调用
void home_assistant_init();
// 按 HA 配置和状态来源按需启动后台任务，停用或推送模式不保留常驻任务
void home_assistant_start();
// 注册独立的 HA 通道开关、打印机状态配置、实体发现与通道控制路由
void home_assistant_register_routes(WebServer &server);
// 清除已保存的 HA 配置并重置运行状态，返回 false 时原配置仍生效
bool home_assistant_reset();
// 联网后按通道控制开关发布或撤回 mDNS 发现服务，无需配置 HA 地址和令牌
void home_assistant_sync_mdns();
// 清除 mDNS 已发布标记，供 mDNS 重启时重新发布
void home_assistant_reset_mdns();
// HA 两项状态均有效且确认打印中时，允许当前使用通道执行霍尔停转和五通持续压下检测
bool home_assistant_printing();
// 读取风扇联动所需的 HA 打印任务状态
FanPrintSample home_assistant_fan_state();
// 向状态对象写入 HA 快照
void home_assistant_append_status(JsonObject out);

#else

// 非 ESP32 平台没有 HA 网络功能，固定返回未在打印
static inline bool home_assistant_printing() { return false; }

#endif
