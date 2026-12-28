#pragma once

#if defined(ARDUINO_ARCH_ESP32)

#include <Arduino.h>
#include <ArduinoJson.h>

namespace Json {
    // 严格解析整段 JSON 文本，要求整段只有一个 JSON 值
    bool parse(JsonDocument &doc, const char *text, size_t length);

    // 读取字符串字段，字段存在且为字符串时返回 true
    bool string(JsonVariantConst object, const char *key, String &value);

    // 判断对象是否包含指定字段，区分缺失与显式 null
    bool has(JsonVariantConst object, const char *key);

    // 读取范围内的无符号整数，拒绝小数和越界值
    bool uint(JsonVariantConst object, const char *key, uint32_t &value, uint32_t maximum = UINT32_MAX);

    // 读取带范围约束的数字，可选是否接受小数
    bool number(JsonVariantConst object, const char *key, double &value, double minimum, double maximum,
                bool allow_fractional = false);

    // 按指定小数位四舍五入，配合 ArduinoJson 的最短表示保留原始精度
    double round(double value, int digits);

    // 生成包含 ok 和 msg 字段的标准 JSON 响应
    String message(bool ok, const char *message);

    // 序列化文档并覆盖写入字符串，保留已有缓冲容量
    bool write(const JsonDocument &doc, String &out);
}

#endif
