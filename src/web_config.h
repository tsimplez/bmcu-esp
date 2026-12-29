#pragma once

// ============================================================
// Web 管理（仅 ESP32 有效）
//  - 上电连不上已保存的 WiFi 时打开配网热点，浏览器自动弹出配网页
//  - 已保存网络连接失败后等待 30 秒重试，单次限时 15 秒；连接成功后关闭热点，运行中掉线也会重连
//  - 连上 WiFi 后通过 http://<IPv4>/、http://[<IPv6>]/ 或 http://<mDNS名称>.local/ 访问管理页面
// 非 ESP32 平台（RP2040）为空实现，不影响编译
// ============================================================

#if defined(ARDUINO_ARCH_ESP32)

// setup() 中调用
void web_config_init();
// loop() 中调用
void web_config_run();

// 检查设备是否允许维护，不允许时已向客户端回复 409
bool web_config_maintenance_required();

// 处理手动进料、退料或停止请求，供网页与 Home Assistant 共用
void web_config_handle_manual_motor();

// 保存单通道状态或退料超时，供网页与 Home Assistant 共用
// timeout 为 true 时只处理退料超时，为 false 时只处理通道状态
void web_config_save_channel_setting(bool timeout);

#else

static inline void web_config_init() {}
static inline void web_config_run() {}

#endif
