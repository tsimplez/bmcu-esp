#include "AS5600.h"
#include "platform.h"
#include <cmath>
// Arduino Mbed 在 Arduino.h 中定义 abs 宏，须在其加载后清除，避免破坏 <random> 中的 std::abs。
#undef abs
#include <random>
#include "log_bus.h"

// 随机数生成器（用于模拟传感器数据） 固定种子的随机数生成器，保证每次上电的模拟距离抖动可复现
std::mt19937 generator(12345);

// 正态采样一次生成两个值，缓存另一个供下一轮使用
static bool as5600_jitter_cached = false;
static float as5600_jitter_next = 0.0f;

/**
 * 生成模拟距离使用的正态抖动
 * @return 均值为 0、标准差为 0.00083 的单精度采样值
 * 直接将 MT19937 高 24 位转为均匀数，再用极坐标法生成正态分布；
 * 避免标准分布内部的 long double/logl 路径在部分 RISC-V 工具链中递归溢出
 */
static float as5600_distance_jitter() {
    if (as5600_jitter_cached) {
        as5600_jitter_cached = false;
        return as5600_jitter_next * 0.00083f;
    }
    float x, y, radius;
    do {
        x = static_cast<float>(generator() >> 8) * (1.0f / 8388608.0f) - 1.0f;
        y = static_cast<float>(generator() >> 8) * (1.0f / 8388608.0f) - 1.0f;
        radius = x * x + y * y;
    } while (radius >= 1.0f || radius == 0.0f);
    const float factor = sqrtf(-2.0f * logf(radius) / radius);
    as5600_jitter_next = x * factor;
    as5600_jitter_cached = true;
    return y * factor * 0.00083f;
}

// 上一次生成模拟距离的 millis() 时间，用于按时间增量累计距离
static uint32_t as5600_distance_last_ms = 0;

// 各通道当前模拟角度（0..4095，对应一圈 4096 个计数）
int16_t as5600_current_angle[4] = {0, 0, 0, 0}; // 当前角度值
// 各通道上一次计算速度时的角度，用于求角度差
int16_t as5600_last_angle[4] = {0, 0, 0, 0}; // 上一次角度值
// 各通道上一次计算速度时的 millis() 时间戳
uint32_t as5600_last_time[4] = {0, 0, 0, 0}; // 上一次时间戳
// 各通道最近一次估算的线速度，单位 mm/s
float as5600_speed[4] = {0.0f, 0.0f, 0.0f, 0.0f}; // 速度值

/**
 * 初始化AS5600传感器（模拟版）
 * 重置模拟角度、距离计时、随机种子和正态采样缓存，保证重新初始化可复现
 */
void AS5600_init() {
    // 固定种子便于回放；该数据仍是模拟反馈，不代表真实传感器测量值
    generator.seed(12345u);
    as5600_jitter_cached = false;
    as5600_jitter_next = 0.0f;
    randomSeed(12345u);
    as5600_distance_last_ms = millis();

    // 初始化角度和时间戳
    for (int i = 0; i < 4; i++) {
        as5600_current_angle[i] = random(0, 4096);
        as5600_last_angle[i] = as5600_current_angle[i];
        as5600_last_time[i] = millis();
        as5600_speed[i] = 0.0f;
    }

    LOG_MAIN("AS5600 初始化成功");
}

/**
 * 获取模拟的AS5600距离数据
 * @return 按时间增量计算的模拟距离；同一毫秒重复调用返回 0
 * 使用单精度正态抖动并限制距离范围，最长只累计 100 毫秒
 */
float AS5600_get_distance_E() {
    // 以时间增量生成模拟送料距离，避免主循环频率改变累计速度
    const uint32_t now = millis();
    uint32_t dt_ms = now - as5600_distance_last_ms;
    as5600_distance_last_ms = now;
    if (!dt_ms) return 0.0f;
    if (dt_ms > 100u) dt_ms = 100u; // 异常长调度间隔不制造大跳变

    const float scale = static_cast<float>(dt_ms) / 10.0f;
    const float nominal = 0.0055f * scale;
    const float jitter = as5600_distance_jitter() * sqrtf(scale);
    const float lower = 0.003f * scale;
    const float upper = 0.008f * scale;
    const float distance = nominal + jitter;
    return distance < lower ? lower : distance > upper ? upper : distance;
}

/**
 * 获取模拟的AS5600原始角度值
 * @param channel 通道号（0-3）
 * @return 模拟的角度值
 * 生成模拟的角度数据，用于测试
 */
uint16_t AS5600_get_raw_angle(const uint8_t channel) {
    if (channel >= 4) return 0;

    // 模拟角度值的连续变化
    const uint32_t now = millis();
    const uint32_t time_diff = now - as5600_last_time[channel];

    // 计算角度增量（模拟电机转动）
    const int16_t angle_increment = rand() % 10 - 5; // -5到4的随机增量

    // 更新角度值，确保在0-4095之间循环
    as5600_current_angle[channel] = (as5600_current_angle[channel] + angle_increment) % 4096;
    if (as5600_current_angle[channel] < 0) {
        as5600_current_angle[channel] += 4096;
    }

    // 计算速度
    int32_t angle_diff = as5600_current_angle[channel] - as5600_last_angle[channel];
    if (angle_diff > 2048) angle_diff -= 4096;
    if (angle_diff < -2048) angle_diff += 4096;

    if (time_diff > 0) {
        const float dist_mm = (float) angle_diff * AS5600_MM_PER_CNT;
        as5600_speed[channel] = dist_mm / static_cast<float>(time_diff) * 1000.0f; // mm/s
    }

    // 更新最后角度和时间
    as5600_last_angle[channel] = as5600_current_angle[channel];
    as5600_last_time[channel] = now;

    return as5600_current_angle[channel];
}

/**
 * 获取模拟的AS5600磁场状态
 * @param channel 通道号（0-3）
 * @return 磁场状态
 * 返回模拟的磁场状态，始终为正常
 */
AS5600_magnet_stu AS5600_get_magnet_stu(const uint8_t channel) {
    if (channel >= 4) return AS5600_offline;

    // 始终返回正常磁场状态
    return AS5600_normal;
}

/**
 * 检查AS5600是否在线
 * @param channel 通道号（0-3）
 * @return 是否在线
 * 返回模拟的在线状态，始终为在线
 */
bool AS5600_is_online(const uint8_t channel) {
    if (channel >= 4) return false;

    // 始终返回在线状态
    return true;
}

/**
 * 获取模拟的AS5600速度
 * @param channel 通道号（0-3）
 * @return 速度值
 * 返回模拟的速度数据
 */
float AS5600_get_speed(const uint8_t channel) {
    if (channel >= 4) return 0.0f;
    return as5600_speed[channel];
}
