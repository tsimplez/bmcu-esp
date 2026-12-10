#pragma once

#if defined(ARDUINO_ARCH_ESP32)

#include "PCF8575_PinMap.h"
#include "io_config.h"
#include "platform.h"
#include <memory>

// 按有效引脚数量限制申请内存，接线校验再扣除各平台保留脚和其他功能占用
constexpr size_t FAN_CONFIG_CAPACITY = PCF8575_VIRTUAL_PIN_BASE + PCF8575_VIRTUAL_PIN_COUNT;
constexpr uint16_t FAN_MAX_FINISH_MINUTES = 1440;
constexpr int16_t FAN_MIN_TEMP = -400;
constexpr int16_t FAN_MAX_TEMP = 850;

enum class FanDrive : uint8_t { Switch, Pwm };
enum class FanTempSource : uint8_t { None, Aht20, Bmp280 };
enum class FanPrintState : uint8_t { Unavailable, Idle, Running, Paused, Finished };
enum FanReason : uint8_t { FAN_PRINTING = 1, FAN_FINISHED = 2, FAN_TEMPERATURE = 4, FAN_SENSOR_FAULT = 8 };

// FLASH 记录字段使用固定宽度，温度为十分之一摄氏度
struct FanConfig {
    char name[32] = {};
    uint16_t finish_minutes = 0;
    int16_t stop_temp = 320, start_temp = 350, full_temp = 450;
    uint8_t pin = PIN_NONE, enabled = 0;
    FanDrive drive = FanDrive::Switch;
    uint8_t active_high = 1, print_duty = 0, finish_duty = 100, min_duty = 40, fault_full = 0;
    FanTempSource sensor = FanTempSource::None;
    uint8_t reserved = 0;
};
static_assert(sizeof(FanConfig) == 50 && PCF8575_VIRTUAL_PIN_LIMIT < PIN_NONE);

struct FanConfigs {
    std::unique_ptr<FanConfig[]> entries;
    size_t count = 0;
};

struct FanPrintSample {
    FanPrintState state;
    uint32_t generation;
};

struct FanStatus {
    float temperature_c;
    uint32_t remaining_s;
    uint8_t duty, reasons;
    bool ready, temperature_valid;
};

bool fan_pin_available(int pin, FanDrive drive, const IoConfig &io, int channels, const IoBusConfig *bus = nullptr);
bool fan_configs_validate(const FanConfigs &configs, const IoConfig &io, int channels, const IoBusConfig *bus, String *error = nullptr);
const FanConfigs &fan_control_configs();
void fan_control_load_configs(FanConfigs configs);
void fan_control_apply_rules(FanConfigs configs);
bool fan_control_same_wiring(const FanConfigs &candidate);
bool fan_control_uses_pin(int pin);
void fan_control_init();
void fan_control_run();
void fan_control_stop_outputs();
FanStatus fan_control_status(const FanConfig &config);

#endif
