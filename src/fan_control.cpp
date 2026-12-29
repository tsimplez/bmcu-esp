#include "fan_control.h"

#if defined(ARDUINO_ARCH_ESP32)

#include "env_sensor.h"
#include "log_bus.h"
#include "settings_storage.h"
#include "home_assistant.h"
#include <cstring>
#include <utility>

namespace {
constexpr uint32_t MINUTE_MS = 60000;
constexpr uint32_t UPDATE_INTERVAL_MS = 100;

struct OutputState {
    uint8_t pwm_channel = 0;
    uint8_t duty = 0;
    uint8_t reasons = 0;
    bool ready = false;
    bool temperature_active = false;
};

struct Temperature {
    float celsius = 0;
    bool valid = false;
};

FanConfigs current;
OutputState outputs[PCF8575_VIRTUAL_PIN_LIMIT];
Temperature aht20, bmp280;
uint32_t last_update_ms = 0;
uint32_t ha_generation = 0;
uint32_t finished_ms = 0;
bool job_seen = false, cooling = false;

/**
 * 校验一路风扇的参数并登记通过校验的硬件资源
 * @param config 风扇配置
 * @param io 候选通道接线
 * @param channels 候选启用通道数
 * @param bus 候选总线接线，空指针使用当前接线
 * @param used 已登记的风扇引脚
 * @param pwm_count 已登记的 PWM 路数
 * @return 错误说明，空指针表示校验成功
 */
const char *config_error(const FanConfig &config, const IoConfig &io, const int channels,
                         const IoBusConfig *bus, bool *used, size_t &pwm_count) {
    if (!memchr(config.name, '\0', sizeof(config.name)) || config.reserved ||
        config.enabled > 1 || config.active_high > 1 || config.fault_full > 1 ||
        config.sensor > FanTempSource::Bmp280 || config.drive > FanDrive::Pwm ||
        config.print_duty > 100 || config.finish_duty < 1 || config.finish_duty > 100 ||
        config.min_duty < 1 || config.min_duty > 100 || config.finish_minutes > FAN_MAX_FINISH_MINUTES ||
        config.stop_temp < FAN_MIN_TEMP || config.stop_temp > FAN_MAX_TEMP ||
        config.start_temp < FAN_MIN_TEMP || config.start_temp > FAN_MAX_TEMP ||
        config.full_temp < FAN_MIN_TEMP || config.full_temp > FAN_MAX_TEMP ||
        (config.sensor != FanTempSource::None && (config.stop_temp >= config.start_temp ||
            (config.drive == FanDrive::Pwm && config.start_temp >= config.full_temp))))
        return "风扇参数无效";
    if (!fan_pin_available(config.pin, config.drive, io, channels, bus)) return "风扇引脚不可用或已被占用";
    if (used[config.pin]) return "风扇引脚重复使用";
    if (config.drive == FanDrive::Pwm && pwm_count >= hal_fan_pwm_capacity()) return "PWM 通道已用完";
    used[config.pin] = true;
    pwm_count += config.drive == FanDrive::Pwm;
    return nullptr;
}

/**
 * 按 HA 中观察到的任务状态推进完成后定时
 * @param sample HA 打印状态与配置代次
 * @param now 当前毫秒时间
 * 先观察到打印中，再接受完成；暂停延续本次任务，失联清除待确认任务
 */
void update_print(const FanPrintSample sample, const uint32_t now) {
    if (sample.generation != ha_generation) {
        ha_generation = sample.generation;
        job_seen = cooling = false;
    }
    if (sample.state == FanPrintState::Running) {
        cooling = false;
        job_seen = true;
    } else if (sample.state != FanPrintState::Paused) {
        if (sample.state == FanPrintState::Finished && job_seen) {
            cooling = true;
            finished_ms = now;
        }
        job_seen = false;
    }
    if (cooling && now - finished_ms >= FAN_MAX_FINISH_MINUTES * MINUTE_MS) cooling = false;
}

/**
 * 查询某路风扇完成后还需运行多久
 * @param config 风扇配置
 * @param now 当前毫秒时间
 * @return 剩余毫秒数，零表示规则未触发或已到期
 */
uint32_t remaining_ms(const FanConfig &config, const uint32_t now) {
    const uint32_t duration = config.finish_minutes * MINUTE_MS;
    const uint32_t elapsed = now - finished_ms;
    return config.enabled && cooling && elapsed < duration ? duration - elapsed : 0;
}

/**
 * 查询温控规则选择的环境读数
 * @param source 温度来源
 * @return 本轮读数和有效性，未选时为无效
 */
Temperature temperature_for(const FanTempSource source) {
    if (source == FanTempSource::Aht20) return aht20;
    if (source == FanTempSource::Bmp280) return bmp280;
    return {};
}

/**
 * 根据温度滞回及调速区间计算当前温控占空比
 * @param config 风扇配置
 * @param output 本路的滞回与触发状态
 * @return 温控请求的占空比（0～100）
 */
uint8_t temperature_duty(const FanConfig &config, OutputState &output) {
    const Temperature sample = temperature_for(config.sensor);
    if (!sample.valid) {
        output.temperature_active = false;
        output.reasons |= FAN_SENSOR_FAULT;
        return config.fault_full ? 100 : 0;
    }
    const float tenths = sample.celsius * 10;
    output.temperature_active = output.temperature_active ? tenths > config.stop_temp : tenths >= config.start_temp;
    if (!output.temperature_active) return 0;
    output.reasons |= FAN_TEMPERATURE;
    if (config.drive == FanDrive::Switch || tenths >= config.full_temp) return 100;
    if (tenths <= config.start_temp) return config.min_duty;
    return static_cast<uint8_t>(config.min_duty + 0.5f + (100 - config.min_duty) *
        (tenths - config.start_temp) / (config.full_temp - config.start_temp));
}

/**
 * 应用一路风扇的输出
 * @param config 风扇配置
 * @param output 当前硬件状态
 * @param duty 目标占空比（0～100）
 * 在线且输出发生变化时才写引脚；扩展芯片恢复后重新写入当前需求
 */
void apply_output(const FanConfig &config, OutputState &output, const uint8_t duty) {
    const bool expanded = IS_PCF8575_VIRTUAL_PIN(config.pin);
    const bool online = expanded ? PCF8575_pin_is_online(config.pin) : output.ready;
    if (!online) {
        output.ready = false;
        return;
    }
    if (output.ready && output.duty == duty) return;
    if (config.drive == FanDrive::Pwm) {
        output.ready = hal_fan_pwm_write(output.pwm_channel, duty);
        if (!output.ready) LOG_MAIN("[fan] IO%d 的 PWM 写入失败", config.pin);
    } else {
        digitalWrite_PCF8575(config.pin, (duty != 0) == config.active_high ? HIGH : LOW);
        output.ready = !expanded || PCF8575_pin_is_online(config.pin);
    }
    if (output.ready) output.duty = duty;
}
}

/**
 * 判断接线是否允许绑定指定驱动的风扇
 * @param pin 待检查的引脚
 * @param drive 开关或 PWM 驱动
 * @param io 候选通道接线
 * @param channels 候选启用通道数
 * @param bus 候选总线接线，空指针使用当前接线
 * @return 引脚支持该功能且未被通道、I2C、总线或系统占用时返回 true
 */
bool fan_pin_available(const int pin, const FanDrive drive, const IoConfig &io, const int channels,
                       const IoBusConfig *bus) {
    return io_config_pin_available(pin, false, bus) && !io_config_uses_pin(io, channels, pin) &&
           (IS_PCF8575_VIRTUAL_PIN(pin) ? drive == FanDrive::Switch : hal_fan_gpio_output_available(pin));
}

/**
 * 校验全部风扇与候选接线
 * @param configs 待保存的风扇配置
 * @param io 候选通道接线
 * @param channels 候选启用通道数
 * @param bus 候选总线接线，空指针使用当前接线
 * @param error 可选错误说明
 * @return 全部字段、引脚和 PWM 通道分配均有效时返回 true
 */
bool fan_configs_validate(const FanConfigs &configs, const IoConfig &io, const int channels,
                          const IoBusConfig *bus, String *error) {
    if (configs.count > FAN_CONFIG_CAPACITY || (configs.count && !configs.entries)) {
        if (error) *error = "风扇数量超过可用引脚";
        return false;
    }
    bool used[PCF8575_VIRTUAL_PIN_LIMIT] = {};
    size_t pwm_count = 0;
    for (size_t i = 0; i < configs.count; ++i) {
        const auto &config = configs.entries[i];
        if (const char *reason = config_error(config, io, channels, bus, used, pwm_count)) {
            if (error) *error = String(reason) + "：" + io_config_pin_label(config.pin);
            return false;
        }
    }
    return true;
}

/**
 * 读取当前持久化配置的运行期副本
 * @return 已配置的风扇列表
 */
const FanConfigs &fan_control_configs() { return current; }

/**
 * 启动时载入通过记录校验的风扇列表
 * @param configs 从设置记录解出的风扇配置
 * 主控接线变更或个别条目无效时保留其余有效风扇，原始记录由存储层保留
 */
void fan_control_load_configs(FanConfigs configs) {
    bool used[PCF8575_VIRTUAL_PIN_LIMIT] = {};
    size_t pwm_count = 0, retained = 0;
    for (size_t i = 0; i < configs.count; ++i) {
        const auto &config = configs.entries[i];
        if (const char *reason = config_error(config, IO_CONFIG, active_channel_count(), nullptr, used, pwm_count)) {
            LOG_MAIN("[fan] %s：%s", reason, io_config_pin_label(config.pin).c_str());
        } else {
            configs.entries[retained++] = config;
        }
    }
    configs.count = retained;
    current = std::move(configs);
}

/**
 * 应用同一套接线下已保存的风扇规则
 * @param configs 接线未变化的新规则
 * 阈值、传感器或启用状态变化时重新判定滞回，硬件输出在下次主循环更新
 */
void fan_control_apply_rules(FanConfigs configs) {
    for (size_t i = 0; i < configs.count; ++i) {
        const auto &before = current.entries[i];
        const auto &after = configs.entries[i];
        if (before.sensor != after.sensor || before.enabled != after.enabled ||
            before.start_temp != after.start_temp || before.stop_temp != after.stop_temp)
            outputs[after.pin].temperature_active = false;
    }
    current = std::move(configs);
}

/**
 * 判断保存候选是否仍使用当前的全部硬件输出
 * @param candidate 待保存列表
 * @return 引脚、驱动和有效电平逐一相同时返回 true
 */
bool fan_control_same_wiring(const FanConfigs &candidate) {
    if (current.count != candidate.count) return false;
    for (size_t i = 0; i < current.count; ++i) {
        const auto &before = current.entries[i];
        const auto &after = candidate.entries[i];
        if (before.pin != after.pin || before.drive != after.drive || before.active_high != after.active_high) return false;
    }
    return true;
}

/**
 * 查询当前的风扇接线是否占用指定引脚
 * @param pin 要查询的 GPIO 或扩展引脚
 * @return 该引脚已分配给风扇时返回 true，停用规则的风扇仍保留接线
 */
bool fan_control_uses_pin(const int pin) {
    for (size_t i = 0; i < current.count; ++i) {
        if (current.entries[i].pin == pin) return true;
    }
    return false;
}

/**
 * 初始化风扇输出并登记 PCF8575 的空闲电平
 * 启动时在 PCF8575 探测前调用，主控 GPIO 先写入关闭电平再开始驱动
 */
void fan_control_init() {
    uint8_t pwm_channel = 0;
    for (size_t i = 0; i < current.count; ++i) {
        const auto &config = current.entries[i];
        auto &output = outputs[config.pin];
        if (config.drive == FanDrive::Pwm) {
            output.pwm_channel = pwm_channel++;
            output.ready = hal_fan_pwm_init(config.pin, output.pwm_channel, config.active_high);
            if (!output.ready) LOG_MAIN("[fan] IO%d 的 PWM 初始化失败", config.pin);
        } else {
            const uint8_t idle = config.active_high ? LOW : HIGH;
            PCF8575_set_idle_level(config.pin, idle);
            const bool expanded = IS_PCF8575_VIRTUAL_PIN(config.pin);
            if (!expanded) hal_fan_prepare_gpio_output(config.pin, idle);
            pinMode_PCF8575(config.pin, OUTPUT);
            if (!expanded) digitalWrite_PCF8575(config.pin, idle);
            output.ready = !expanded;
        }
    }
}

/**
 * 读取 HA 和环境传感器快照并执行三条自动规则
 * 在主循环限频运行，开关取任一触发，PWM 取最大占空比
 */
void fan_control_run() {
    const uint32_t now = millis();
    if (!current.count || now - last_update_ms < UPDATE_INTERVAL_MS) return;
    last_update_ms = now;
    update_print(home_assistant_fan_state(), now);
    aht20.valid = env_sensor_get_aht20(&aht20.celsius, nullptr);
    bmp280.valid = env_sensor_get_bmp280(&bmp280.celsius, nullptr);
    for (size_t i = 0; i < current.count; ++i) {
        const auto &config = current.entries[i];
        auto &output = outputs[config.pin];
        output.reasons = 0;
        uint8_t duty = 0;
        if (config.enabled) {
            if (job_seen && config.print_duty) {
                output.reasons |= FAN_PRINTING;
                duty = config.print_duty;
            }
            if (remaining_ms(config, now)) {
                output.reasons |= FAN_FINISHED;
                duty = max(duty, config.finish_duty);
            }
            if (config.sensor != FanTempSource::None) {
                const uint8_t thermal_duty = temperature_duty(config, output);
                duty = max(duty, thermal_duty);
            }
        }
        if (duty && config.drive == FanDrive::Switch) duty = 100;
        apply_output(config, output, duty);
    }
}

/**
 * 关闭全部风扇输出
 * 保存新接线后的重启流程在离开网页回调后调用
 */
void fan_control_stop_outputs() {
    for (size_t i = 0; i < current.count; ++i) {
        const auto &config = current.entries[i];
        apply_output(config, outputs[config.pin], 0);
    }
}

/**
 * 获取一路已配置风扇的当前输出与规则状态
 * @param config 当前运行列表中的风扇
 * @return 输出就绪、最近写入占空比、触发原因、温度及剩余秒数
 */
FanStatus fan_control_status(const FanConfig &config) {
    const auto &output = outputs[config.pin];
    const Temperature temp = temperature_for(config.sensor);
    return {temp.celsius, (remaining_ms(config, millis()) + 999) / 1000,
            output.duty, output.reasons, output.ready, temp.valid};
}

#endif
