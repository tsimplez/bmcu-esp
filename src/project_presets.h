#pragma once

#include "platform.h"
#include "settings_storage.h"
#include <initializer_list>

/**
 * 按通道顺序保存项目的接线和默认退料超时
 * 第一项对应通道 1，中间跳过的通道用 {} 占位，末尾未列出的通道使用空接线和通用超时
 */
class ProjectPresetPins {
public:
    /**
     * 定义单个通道的引脚和退料限时，未接引脚使用 PIN_NONE
     * 独立电机模式使用 forward 和 backward，离合模式使用 clutch，电机方向由项目的 shared_motor 指定
     */
    struct Channel {
        int forward = PIN_NONE; ///< 独立电机进料输出
        int backward = PIN_NONE; ///< 独立电机退料输出
        int microswitch = PIN_NONE; ///< 进料微动输入，两种模式共用
        int clutch = PIN_NONE; ///< 本通道的电磁离合控制输出
        int pullback_timeout_s = DEFAULT_PULLBACK_TIMEOUT; ///< 退料超时默认值（3～30 秒），已保存的有效值优先
    };

    /**
     * 创建空接线表，单独提供默认构造以兼容 Pico 工具链的列表初始化
     */
    constexpr ProjectPresetPins() = default;

    /**
     * 保存逐通道接线和退料超时，并按列表条目数记录通道数量
     * @param channels 按通道编号排列的配置，空列表表示未接线
     * 使用固定存储复制列表；超出容量时保留原始数量，交由预设校验拒绝
     */
    constexpr ProjectPresetPins(std::initializer_list<Channel> channels) : count_(channels.size()) {
        size_t ch = 0;
        for (const auto &channel: channels) {
            if (ch == IO_CONFIG_MAX_CHANNELS) break;
            values_[ch++] = channel;
        }
    }

    /**
     * 合并平台默认电机和微动数组，并从数组长度推导通道数量
     * @param motors 各通道的进料和退料引脚
     * @param switches 对应通道的微动引脚
     */
    template<size_t N>
    constexpr ProjectPresetPins(const int (&motors)[N][2], const int (&switches)[N]) : count_(N) {
        static_assert(N <= IO_CONFIG_MAX_CHANNELS, "项目通道数量超过存储容量");
        for (size_t ch = 0; ch < N; ++ch) {
            values_[ch] = {motors[ch][0], motors[ch][1], switches[ch]};
        }
    }

    /**
     * 获取显式列出的通道数量
     * @return 接线条目数，包含全部为 PIN_NONE 的占位通道
     */
    [[nodiscard]] constexpr size_t size() const { return count_; }

    /**
     * 获取指定通道的预设值
     * @param ch 存储容量内从 0 起的通道下标
     * @return 该通道的接线及退料超时，未列出的通道返回默认构造的配置
     */
    constexpr const Channel &operator[](const size_t ch) const { return values_[ch]; }

    /**
     * 检查各通道的退料超时，供编译期和应用预设前校验
     * @return true 表示所有通道的退料超时均有效
     */
    [[nodiscard]] constexpr bool pullback_timeouts_valid() const {
        for (const auto &channel: values_)
            if (!settings_pullback_timeout_valid(channel.pullback_timeout_s)) return false;
        return true;
    }

private:
    size_t count_ = 0;
    Channel values_[IO_CONFIG_MAX_CHANNELS] = {};
};

/**
 * 描述项目适用的芯片、总线、驱动模式和逐通道默认配置
 * 预设只用于生成设置，Flash 仍按 SettingsData 的固定布局保存
 */
struct ProjectPreset {
    const char *id{};
    const char *name{};
    const char *target{};
    int ams{};
    IoBusConfig bus{};
    ProjectPresetPins pins; // 通道数由条目数推导，未列出的通道统一清空
    int switch_pin = PIN_SWITCH; // 五通总微动默认引脚，未指定时采用平台默认值
    int hall[IO_CONFIG_MAX_CHANNELS] = {
        // 各通道霍尔默认不接；项目可按实际 ADC 接线单独指定
        PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE,
        PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE, PIN_NONE
    };
    bool clutch_enabled = false;
    int shared_motor[2] = {PIN_NONE, PIN_NONE}; // 共享电机的进料、退料引脚
    int clutch_active_level = HIGH;
    const char *legacy_id{}; // 改名前的项目 ID，仅用于兼容旧版网页和接入方的设置请求
};

// 大板电磁离合八色 PCB2，按电磁接口 1～8 排列，W1 单独接 GP26
static constexpr ProjectPreset PICO_CLUTCH_8 = {
    .id = "pico-clutch-8", .name = "RP2040(大板电磁离合8色)", .target = "pico", .ams = 2,
    .bus = {.rx = 1, .tx = 0, .de = 2, .mode = RS485_MODE_DE, .sda = 6, .scl = 7},
    .pins = {
        {.microswitch = 26, .clutch = 8, .pullback_timeout_s = 7}, // 通道 1
        {.microswitch = 22, .clutch = 9, .pullback_timeout_s = 7}, // 通道 2
        {.microswitch = 21, .clutch = 10, .pullback_timeout_s = 7}, // 通道 3
        {.microswitch = 20, .clutch = 11, .pullback_timeout_s = 7}, // 通道 4
        {.microswitch = 19, .clutch = 12, .pullback_timeout_s = 7}, // 通道 5
        {.microswitch = 18, .clutch = 13, .pullback_timeout_s = 7}, // 通道 6
        {.microswitch = 17, .clutch = 14, .pullback_timeout_s = 7}, // 通道 7
        {.microswitch = 16, .clutch = 15, .pullback_timeout_s = 7} // 通道 8
    },
    .switch_pin = PIN_NONE, .clutch_enabled = true, .shared_motor = {4, 5}, .clutch_active_level = HIGH
};
static_assert(PICO_CLUTCH_8.pins.pullback_timeouts_valid(), "八色离合大板各通道的退料超时必须为 3～30 秒");

// 项目接线的唯一数据源：新增项目只需追加记录，ID 保持唯一且稳定
// pins 每项对应一个通道，最多 ams * 4 项；跳过中间通道时填 {}
// PCF8575 每片使用 0～7、10～17 偏移，起始编号为 50、70、90、110
static constexpr ProjectPreset PROJECT_PRESETS[] = {
    {
        .id = "esp32c3-闪亮团子", .name = "esp32c3(闪亮团子 pcb 8色)", .target = "esp32c3", .ams = 2,
        .bus = {.rx = 10, .tx = 7, .de = 6, .mode = RS485_MODE_RXTX, .sda = 4, .scl = 5},
        .pins = {
            {.forward = 55, .backward = 54, .microswitch = 50}, {.forward = 56, .backward = 57, .microswitch = 52},
            {.forward = 60, .backward = 61, .microswitch = 67}, {.forward = 63, .backward = 62, .microswitch = 65},
            {.forward = 75, .backward = 74, .microswitch = 70}, {.forward = 76, .backward = 77, .microswitch = 72},
            {.forward = 80, .backward = 81, .microswitch = 87}, {.forward = 83, .backward = 82, .microswitch = 85}
        },
        .legacy_id = "esp32c3-tuanzi"
    },
    /// esp32c3-小小团子
    // 2	  RS485 DE    启动绑带脚，复位时建议保持高电平
    // 8、9	  电机1        启动绑带脚，GPIO9 还连接 BOOT 按键
    // 11	  未使用        固件保留
    // 14～17 未使用        Flash 占用
    // 18、19 I2C SCL、SDA 与原生 USB 共用
    // 20、21 电机4        与 UART0 共用，经典款存在硬件冲突风险
    {
        .id = "esp32c3-小小团子", .name = "esp32c3(小小团子 pcb 6色)", .target = "esp32c3", .ams = 2,
        .bus = {.rx = 6, .tx = 7, .de = 2, .mode = RS485_MODE_RXTX, .sda = 19, .scl = 18},
        .pins = {
            {.forward = 8, .backward = 9, .microswitch = PIN_NONE},
            {.forward = 5, .backward = 10, .microswitch = PIN_NONE},
            {.forward = 12, .backward = 13, .microswitch = PIN_NONE},
            {.forward = 20, .backward = 21, .microswitch = PIN_NONE},
            {.forward = 0, .backward = 1, .microswitch = PIN_NONE},
            {.forward = 3, .backward = 4, .microswitch = PIN_NONE}
        },
        .legacy_id = "esp32c3-lite"
    },
    {
        .id = "top-ams", .name = "top-ams(pcb 8色 mqtt局域网方案)", .target = "esp32c3", .ams = 2,
        .bus = {
            .rx = PIN_NONE, .tx = PIN_NONE, .de = PIN_NONE, .mode = RS485_MODE_RXTX, .sda = PIN_NONE, .scl = PIN_NONE
        },
        .pins = {
            {.forward = 2, .backward = 3, .microswitch = PIN_NONE},
            {.forward = 10, .backward = 6, .microswitch = PIN_NONE},
            {.forward = 5, .backward = 4, .microswitch = PIN_NONE},
            {.forward = 8, .backward = 9, .microswitch = PIN_NONE},
            {.forward = 0, .backward = 1, .microswitch = PIN_NONE},
            {.forward = 20, .backward = 21, .microswitch = PIN_NONE},
            {.forward = 12, .backward = 13, .microswitch = PIN_NONE},
            {.forward = 18, .backward = 19, .microswitch = PIN_NONE}
        }
    },
    PICO_CLUTCH_8,
    {
        .id = "esp32s3-闪亮团子", .name = "esp32s3(闪亮团子 pcb 8色)", .target = "esp32s3", .ams = 2,
        .bus = {.rx = 40, .tx = 39, .de = PIN_NONE, .mode = RS485_MODE_RXTX, .sda = 47, .scl = 38},
        .pins = {
            {.forward = 55, .backward = 54, .microswitch = 50}, {.forward = 56, .backward = 57, .microswitch = 52},
            {.forward = 60, .backward = 61, .microswitch = 67}, {.forward = 63, .backward = 62, .microswitch = 65},
            {.forward = 75, .backward = 74, .microswitch = 70}, {.forward = 76, .backward = 77, .microswitch = 72},
            {.forward = 80, .backward = 81, .microswitch = 87}, {.forward = 83, .backward = 82, .microswitch = 85}
        },
        .legacy_id = "esp32s3-tuanzi"
    },
};

// 按项目预设展开通道接线
void project_preset_io(const ProjectPreset &preset, IoConfig &config);

// 校验目标平台、退料超时与接线冲突
bool project_preset_validate(const ProjectPreset &preset, String *error = nullptr);

// 按当前或历史 ID 查找预设，未找到时返回 nullptr
const ProjectPreset *project_preset_find(const char *id);

// 根据接线返回当前预设 ID，自定义接线返回空字符串
const char *project_preset_match(const SettingsData &settings);

// 把已校验的预设应用到候选设置，保留有效的退料超时
void project_preset_apply(const ProjectPreset &preset, SettingsData &settings);
