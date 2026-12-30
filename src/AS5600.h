#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 保留旧版AS5600接口使用的引脚常量
#define BMCU_AS5600_SDA 4
#define BMCU_AS5600_SCL 5

// AS5600角度换算常量
#define AS5600_RAW_TO_DEGREES     (360.0 / 4096)
#define AS5600_DEGREES_TO_RAW     (4096 / 360.0)
#define AS5600_PI 3.14159265358979323846
#define AS5600_MM_PER_CNT         (-(AS5600_PI * 7.5f) / 4096.0f)

/** AS5600磁场状态 */
enum AS5600_magnet_stu {
    AS5600_low = 1,
    AS5600_high = 2,
    AS5600_offline = -1,
    AS5600_normal = 0
};

/** 各模拟通道当前角度，范围为0到4095 */
extern int16_t as5600_current_angle[4];
/** 各模拟通道上次计算速度时的角度 */
extern int16_t as5600_last_angle[4];
/** 各模拟通道上次计算速度时的毫秒时间戳 */
extern uint32_t as5600_last_time[4];
/** 各模拟通道最近一次计算的速度，单位为毫米每秒 */
extern float as5600_speed[4];

/**
 * 初始化模拟AS5600角度与距离数据
 * 重置模拟角度、时间戳、随机种子和正态采样缓存，保证重新初始化可复现
 */
void AS5600_init(void);

/**
 * 获取模拟AS5600距离数据
 * @return 按时间增量计算的模拟距离
 * 使用单精度正态抖动并限制距离范围，最长只累计100毫秒
 */
float AS5600_get_distance_E(void);

/**
 * 获取指定通道的模拟AS5600原始角度
 * @param channel 通道号，范围为0到3
 * @return 模拟的12位角度值，通道无效时返回0
 */
uint16_t AS5600_get_raw_angle(uint8_t channel);

/**
 * 获取指定通道的模拟AS5600磁场状态
 * @param channel 通道号，范围为0到3
 * @return 模拟磁场状态，通道无效时返回离线
 */
enum AS5600_magnet_stu AS5600_get_magnet_stu(uint8_t channel);

/**
 * 检查指定通道的模拟AS5600是否在线
 * @param channel 通道号，范围为0到3
 * @return 通道有效时返回true
 */
bool AS5600_is_online(uint8_t channel);

/**
 * 获取指定通道最近一次计算的模拟AS5600速度
 * @param channel 通道号，范围为0到3
 * @return 模拟速度，单位为毫米每秒，通道无效时返回0
 */
float AS5600_get_speed(uint8_t channel);

#ifdef __cplusplus
}
#endif
