#include "project_presets.h"
#include <cstring>
#include <cstddef>

/**
 * 展开项目的完整通道接线
 * @param preset 项目预设
 * @param config 输出的通道配置
 * 按 pins 条目数展开电机、离合与输入，清空未列出的通道；数字微动默认低电平触发
 */
void project_preset_io(const ProjectPreset &preset, IoConfig &config) {
    io_config_set_clutch_defaults(config);
    config.switch_pin = preset.switch_pin;
    config.microswitch_active_level = config.buffer_switch_active_level = LOW;
    config.clutch_enabled = preset.clutch_enabled;
    if (preset.clutch_enabled) {
        memcpy(config.shared_motor, preset.shared_motor, sizeof(config.shared_motor));
        config.clutch_engage_ms = preset.clutch_engage_ms;
        config.clutch_release_ms = preset.clutch_release_ms;
    }
    for (size_t ch = 0; ch < IO_CONFIG_MAX_CHANNELS; ++ch) {
        const auto pins = ch < preset.pins.size() ? preset.pins[ch] : ProjectPresetPins::Channel{};
        config.motor[ch][0] = pins.forward;
        config.motor[ch][1] = pins.reverse;
        config.clutch[ch] = pins.clutch;
        config.microswitch[ch] = pins.microswitch;
        config.buffer_switch[ch] = pins.buffer;
        config.hall[ch] = ch < preset.pins.size() ? preset.hall[ch] : PIN_NONE;
    }
}

/**
 * 校验项目与当前板型及整套接线是否兼容
 * @param preset 待检查的预设
 * @param error 可选的错误说明
 * @return true 表示可以应用
 * pins 条目数不得超过 AMS 通道数；使用候选总线检查全部冲突，不修改当前生效配置
 */
bool project_preset_validate(const ProjectPreset &preset, String *error) {
    if (strcmp(preset.target, hal_project_target()) != 0) {
        if (error) *error = "项目不适用于当前板型";
        return false;
    }
    if (preset.ams < 1 || preset.ams > IO_CONFIG_MAX_CHANNELS / 4 ||
        preset.pins.size() > static_cast<size_t>(preset.ams * 4)) {
        if (error) *error = "项目的 AMS 数量或通道配置无效";
        return false;
    }
    const auto &bus = preset.bus;
    if ((bus.sda == PIN_NONE) != (bus.scl == PIN_NONE)) {
        if (error) *error = "项目的 SDA/SCL 必须同时配置或同时留空";
        return false;
    }
    IoConfig io{};
    project_preset_io(preset, io);
    const ChannelHardwareConfig hardware{.buffer_mode = preset.buffer_mode};
    return io_config_bus_validate(bus.rx, bus.tx, bus.de, bus.mode, bus.sda, bus.scl,
                                  io, preset.ams * 4, error) &&
        (bus.sda == PIN_NONE || io_config_i2c_validate(bus.sda, bus.scl, io, preset.ams * 4, error, &bus)) &&
        io_config_validate(io, preset.ams * 4, error, &bus, &hardware);
}

/**
 * 按稳定 ID 查找项目
 * @param id 请求中的项目 ID
 * @return 对应预设；不存在时返回 nullptr
 */
const ProjectPreset *project_preset_find(const char *id) {
    if (id) for (const auto &preset : PROJECT_PRESETS)
        if (strcmp(id, preset.id) == 0) return &preset;
    return nullptr;
}

/**
 * 把预设接线写入候选设置
 * @param preset 已通过校验的项目
 * @param settings 由当前快照创建的候选设置
 * 替换总线、通道接线与缓冲模式，保留用户校准和明确的在线/离线设置；无进料微动的双 ADC 通道从自动改为在线
 * 共享电机约束并发为 1；CRC 由存储接口重新计算
 */
void project_preset_apply(const ProjectPreset &preset, SettingsData &settings) {
    settings.ams_count = preset.ams;
    settings.rs485_mode = preset.bus.mode;
    settings.bus_rx = preset.bus.rx;
    settings.bus_tx = preset.bus.tx;
    settings.bus_de = preset.bus.de;
    settings.pcf_sda = preset.bus.sda;
    settings.pcf_scl = preset.bus.scl;
    settings.motor_limit = preset.clutch_enabled ? 1 : min(static_cast<int>(settings.motor_limit), preset.ams * 4);
    settings.channel_hardware.buffer_mode = preset.buffer_mode;
    project_preset_io(preset, settings.io_config);
    if (preset.buffer_mode == BUFFER_INPUT_ADC_DUAL) {
        for (int ch = 0; ch < preset.ams * 4; ++ch)
            if (settings.channel_mode[ch] == CHANNEL_MODE_AUTO && settings.io_config.microswitch[ch] == PIN_NONE)
                settings.channel_mode[ch] = CHANNEL_MODE_ONLINE;
    }
}

/**
 * 根据实际接线识别当前项目
 * @param settings 当前设置快照
 * @return 匹配的项目 ID，空字符串表示自定义
 * 比较生效的电机/离合模式、缓冲模式及接线；忽略无效模式的引脚、校准值及仅 RX/TX 模式下的 DE
 */
const char *project_preset_match(const SettingsData &settings) {
    for (const auto &preset : PROJECT_PRESETS) {
        const auto &actual = settings.io_config;
        if (strcmp(preset.target, hal_project_target()) != 0 || settings.ams_count != preset.ams ||
            settings.rs485_mode != preset.bus.mode || settings.bus_rx != preset.bus.rx ||
            settings.bus_tx != preset.bus.tx || settings.pcf_sda != preset.bus.sda ||
            settings.pcf_scl != preset.bus.scl || actual.clutch_enabled != preset.clutch_enabled ||
            settings.channel_hardware.buffer_mode != preset.buffer_mode ||
            (preset.bus.mode == RS485_MODE_DE && settings.bus_de != preset.bus.de)) continue;
        IoConfig io{};
        project_preset_io(preset, io);
        if (io.clutch_enabled) {
            if (memcmp(io.shared_motor, actual.shared_motor, sizeof(io.shared_motor)) != 0 ||
                memcmp(io.clutch, actual.clutch, sizeof(io.clutch)) != 0 ||
                io.clutch_active_level != actual.clutch_active_level || io.clutch_engage_ms != actual.clutch_engage_ms ||
                io.clutch_release_ms != actual.clutch_release_ms) continue;
        } else if (memcmp(io.motor, actual.motor, sizeof(io.motor)) != 0) continue;
        if (io.switch_pin == actual.switch_pin && memcmp(io.microswitch, actual.microswitch, sizeof(io.microswitch)) == 0 &&
            memcmp(io.hall, actual.hall, sizeof(io.hall)) == 0 &&
            memcmp(io.buffer_switch, actual.buffer_switch, sizeof(io.buffer_switch)) == 0 &&
            io.microswitch_active_level == actual.microswitch_active_level &&
            (preset.buffer_mode == BUFFER_INPUT_ADC_DUAL || io.buffer_switch_active_level == actual.buffer_switch_active_level))
            return preset.id;
    }
    return "";
}
