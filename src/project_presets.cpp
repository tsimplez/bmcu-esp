#include "project_presets.h"
#include <cstring>

/**
 * 展开项目的完整通道接线
 * @param preset 项目预设
 * @param config 输出的通道配置
 * 按项目选择独立电机或共享电机与离合，清空另一模式及未列出的通道，恢复默认离合延时
 * 替换五通总微动和霍尔输入，清空缓冲微动，两类通道微动默认低电平触发
 */
void project_preset_io(const ProjectPreset &preset, IoConfig &config) {
    io_config_set_clutch_defaults(config);
    if (preset.clutch_enabled) {
        config.clutch_enabled = 1;
        config.shared_motor[0] = preset.shared_motor[0];
        config.shared_motor[1] = preset.shared_motor[1];
        config.clutch_active_level = preset.clutch_active_level;
    }
    config.switch_pin = preset.switch_pin;
    config.microswitch_active_level = config.buffer_switch_active_level = LOW;
    for (size_t ch = 0; ch < IO_CONFIG_MAX_CHANNELS; ++ch) {
        const auto pins = ch < preset.pins.size() ? preset.pins[ch] : ProjectPresetPins::Channel{};
        config.motor[ch][0] = preset.clutch_enabled ? PIN_NONE : pins.forward;
        config.motor[ch][1] = preset.clutch_enabled ? PIN_NONE : pins.backward;
        if (preset.clutch_enabled) config.clutch[ch] = pins.clutch;
        config.microswitch[ch] = pins.microswitch;
        config.buffer_switch[ch] = PIN_NONE;
        config.hall[ch] = ch < preset.pins.size() ? preset.hall[ch] : PIN_NONE;
    }
}

/**
 * 校验项目的适用平台、逐通道退料超时和整套接线
 * @param preset 待检查的预设
 * @param error 可选的错误说明
 * @return true 表示可以应用
 * pins 条目数不得超过 AMS 通道数，离合项目必须配齐共享电机两脚，使用候选总线检查冲突，不修改当前配置
 */
bool project_preset_validate(const ProjectPreset &preset, String *error) {
    if (strcmp(preset.target, hal_project_target()) != 0) {
        if (error) *error = "项目不适用于当前芯片";
        return false;
    }
    if (preset.ams < 1 || preset.ams > IO_CONFIG_MAX_CHANNELS / 4 ||
        preset.pins.size() > static_cast<size_t>(preset.ams * 4)) {
        if (error) *error = "项目的 AMS 数量或通道配置无效";
        return false;
    }
    if (!preset.pins.pullback_timeouts_valid()) {
        if (error) *error = "项目各通道的退料超时必须为 3～30 秒";
        return false;
    }
    if (preset.clutch_enabled && (preset.shared_motor[0] == PIN_NONE || preset.shared_motor[1] == PIN_NONE)) {
        if (error) *error = "离合项目必须配置共享电机的进料和退料引脚";
        return false;
    }
    const auto &bus = preset.bus;
    if ((bus.sda == PIN_NONE) != (bus.scl == PIN_NONE)) {
        if (error) *error = "项目的 SDA/SCL 必须同时配置或同时留空";
        return false;
    }
    IoConfig io{};
    project_preset_io(preset, io);
    return io_config_bus_validate(bus.rx, bus.tx, bus.de, bus.mode, bus.sda, bus.scl,
                                  io, preset.ams * 4, error) &&
        (bus.sda == PIN_NONE || io_config_i2c_validate(bus.sda, bus.scl, io, preset.ams * 4, error, &bus)) &&
        io_config_validate(io, preset.ams * 4, error, &bus);
}

/**
 * 按当前或历史 ID 查找项目
 * @param id 请求中的项目 ID
 * @return 对应预设；不存在时返回 nullptr
 */
const ProjectPreset *project_preset_find(const char *id) {
    if (id) for (const auto &preset : PROJECT_PRESETS)
        if (strcmp(id, preset.id) == 0 || (preset.legacy_id && strcmp(id, preset.legacy_id) == 0)) return &preset;
    return nullptr;
}

/**
 * 把预设接线写入候选设置
 * @param preset 已通过校验的项目
 * @param settings 由当前快照创建的候选设置
 * 替换总线、电机模式和通道接线，重置离合延时及微动电平，清空缓冲接线
 * 保留有效的逐通道退料超时，越界值才用项目默认值补齐，其他时长不变
 * 约束独立电机并发上限，离合模式运行时固定单路，CRC 由存储接口重新计算
 */
void project_preset_apply(const ProjectPreset &preset, SettingsData &settings) {
    settings.ams_count = preset.ams;
    settings.rs485_mode = preset.bus.mode;
    settings.bus_rx = preset.bus.rx;
    settings.bus_tx = preset.bus.tx;
    settings.bus_de = preset.bus.de;
    settings.pcf_sda = preset.bus.sda;
    settings.pcf_scl = preset.bus.scl;
    settings.motor_limit = min(static_cast<int>(settings.motor_limit), preset.ams * 4);
    for (size_t ch = 0; ch < IO_CONFIG_MAX_CHANNELS; ++ch) {
        if (!settings_pullback_timeout_valid(settings.pullback_timeout[ch]))
            settings.pullback_timeout[ch] = preset.pins[ch].pullback_timeout_s;
    }
    project_preset_io(preset, settings.io_config);
}

/**
 * 根据实际接线识别当前项目
 * @param settings 当前设置快照
 * @return 匹配的项目 ID，空字符串表示自定义
 * 比较当前模式的全部接线、微动和离合电平，包含停用通道，忽略另一模式的接线、退料超时、离合延时及模式 1 的 DE
 */
const char *project_preset_match(const SettingsData &settings) {
    const auto &current = settings.io_config;
    for (const auto &preset : PROJECT_PRESETS) {
        if (current.clutch_enabled != preset.clutch_enabled || strcmp(preset.target, hal_project_target()) != 0 ||
            settings.ams_count != preset.ams ||
            settings.rs485_mode != preset.bus.mode || settings.bus_rx != preset.bus.rx ||
            settings.bus_tx != preset.bus.tx || settings.pcf_sda != preset.bus.sda ||
            settings.pcf_scl != preset.bus.scl ||
            (preset.bus.mode == RS485_MODE_DE && settings.bus_de != preset.bus.de)) continue;
        IoConfig io{};
        project_preset_io(preset, io);
        if (io.clutch_enabled) {
            if (io.clutch_active_level != current.clutch_active_level ||
                memcmp(io.shared_motor, current.shared_motor, sizeof(io.shared_motor)) != 0 ||
                memcmp(io.clutch, current.clutch, sizeof(io.clutch)) != 0) continue;
        } else if (memcmp(io.motor, current.motor, sizeof(io.motor)) != 0) continue;
        if (io.switch_pin == current.switch_pin && io.microswitch_active_level == current.microswitch_active_level &&
            io.buffer_switch_active_level == current.buffer_switch_active_level &&
            memcmp(io.microswitch, current.microswitch, sizeof(io.microswitch)) == 0 &&
            memcmp(io.hall, current.hall, sizeof(io.hall)) == 0 &&
            memcmp(io.buffer_switch, current.buffer_switch, sizeof(io.buffer_switch)) == 0) return preset.id;
    }
    return "";
}
