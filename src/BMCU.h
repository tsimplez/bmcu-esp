#pragma once

#include "main.h"
#include "buffer_adc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BMCU_AS5600_SDA 4
#define BMCU_AS5600_SCL 5

// AS5600相关常量
#define AS5600_RAW_TO_DEGREES     (360.0 / 4096)
#define AS5600_DEGREES_TO_RAW     (4096 / 360.0)
#define AS5600_PI 3.14159265358979323846
#define AS5600_MM_PER_CNT         (-(AS5600_PI * 7.5f) / 4096.0f)

// AS5600模拟变量
extern int16_t as5600_current_angle[4];
extern int16_t as5600_last_angle[4];
extern uint32_t as5600_last_time[4];
extern float as5600_speed[4];

// AS5600磁场状态
enum AS5600_magnet_stu {
    AS5600_low = 1,
    AS5600_high = 2,
    AS5600_offline = -1,
    AS5600_normal = 0
};

// AS5600模拟函数
extern void AS5600_init();
extern float AS5600_get_distance_E();
extern uint16_t AS5600_get_raw_angle(uint8_t channel);
extern AS5600_magnet_stu AS5600_get_magnet_stu(uint8_t channel);
extern bool AS5600_is_online(uint8_t channel);
extern float AS5600_get_speed(uint8_t channel);

void set_color(u_int8_t r, u_int8_t g, u_int8_t b, u_int8_t a);

void rgb_set_breath(int16_t time, uint16_t count);

void set_LED_state(char led, char state);

void debug_info(bool force);

void check_microswitch_status();

enum MotorSource {
    MOTOR_IDLE, // 空闲
    MOTOR_PRINTER, // 打印机
    MOTOR_MANUAL, // 手动
    MOTOR_AUTOLOAD, // 微动辅助
    MOTOR_LAN, // 局域网换料
    MOTOR_TOTAL_SWITCH, // 五通总微动辅助进料
    MOTOR_BUFFER_SWITCH // 通道缓冲微动补料
};

struct MotorStatus {
    int direction; // 当前目标方向：1=进料，-1=退料，0=停止，包含等待离合稳定的动作
    MotorSource source; // 当前动作来源：打印机、手动、进料微动、局域网、五通总微动或缓冲微动
    int32_t remaining_ms; // -1 表示动作不按时长结束
    int queue_position; // 0=未排队，1=下一个执行
    int queued_direction; // 排队任务的目标方向：1=进料，-1=退料，0=无排队任务
    MotorSource queued_source; // 排队任务来源，便于区分打印机和手动操作
};

bool motorCmd(int motorNum, int cmd, MotorSource source = MOTOR_PRINTER, uint32_t duration_ms = 0);

MotorStatus BMCU_motor_status(int motorNum);

int BMCU_running_count();

// 当前驱动模式的有效并发上限；离合模式固定为 1
int BMCU_motor_limit();

void BMCU_stop_motor(int motorNum);

void BMCU_request_stop_motor(int motorNum);

void BMCU_printer_idle(int motorNum);

// 只登记该通道已接受的打印机动作，用于网页停止后等待非进料动作及新的进料请求
void BMCU_printer_motion_requested(int motorNum, bool feeding);

// 保存新的退料超时后，同步正在运行的打印机退料动作剩余时间
void BMCU_apply_pullback_timeout(int motorNum, uint32_t previous_timeout_ms);

bool BMCU_printer_bus_fault();

bool BMCU_can_maintain(bool allow_buffer_feed = false);

bool BMCU_manual_pulse(int motorNum, int cmd, uint32_t duration_ms);

// 当前驱动模式所需引脚是否完整且所属扩展芯片在线，未配置通道不能启动
bool BMCU_channel_motor_ready(int motorNum);

bool BMCU_manual_active();

int BMCU_motor_count();

int BMCU_max_ams_count();

int BMCU_channel_filament_state(int motorNum);

struct BMCUBufferAdcStatus {
    int mv;
    BufferAdcState state;
    BufferAdcFault fault;
};

struct BMCUSharedMotorStatus {
    int current_ma;
    bool pwm_ready;
    bool stalled;
};

BMCUBufferAdcStatus BMCU_buffer_adc_status(int channel);
BMCUSharedMotorStatus BMCU_shared_motor_status();

// 主循环采样的五通总微动状态：1=已压下，0=未压下，-1=输入不可用或等待采样
int BMCU_total_switch_state();
// 本次连续压下的整秒数，未压下或输入不可用时为 -1
int BMCU_total_switch_pressed_elapsed_s();

struct BMCUTotalSwitchPauseStatus {
    int elapsed_s; // 暂停保护已计时的整秒数；未计时为 -1
    int timeout_s; // 本次计时所用的超时，未计时时为当前配置值
};

BMCUTotalSwitchPauseStatus BMCU_total_switch_pause_status();

void BMCU_apply_channel_modes(int channel = -1);

// 登记接线变更，下一轮 BMCU_run() 应用到硬件
void BMCU_apply_io_config();

extern void BMCU_init();
extern void BMCU_run();
extern void BMCU_motion();

#ifdef __cplusplus
}
#endif
