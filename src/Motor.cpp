#include "Motor.h"
#include "PCF8575_PinMap.h"
#include "platform.h"

#define DEFAULT_PWM_DUTY_CYCLE 255 // 默认 PWM 占空比（0-255）

/**
 * 检查两个电机方向引脚的扩展芯片状态
 * @param forwardPin 进料引脚
 * @param backwardPin 退料引脚
 * @return 两方向均已配置且所属扩展芯片在线时为 true
 * 查询缓存状态，在关闭相反方向及启动后及时拒绝本轮写入产生的传输故障
 */
static bool motor_pins_ready(const int forwardPin, const int backwardPin) {
    if (forwardPin == PIN_NONE || backwardPin == PIN_NONE) return false;
    return (!IS_PCF8575_VIRTUAL_PIN(forwardPin) || PCF8575_pin_is_online(forwardPin)) &&
           (!IS_PCF8575_VIRTUAL_PIN(backwardPin) || PCF8575_pin_is_online(backwardPin));
}

/**
 * 默认电机构造函数
 * 创建一个尚未绑定引脚的电机对象，后续可通过 setPins() 绑定
 */
Motor::Motor()
    : pin1(PIN_NONE), pin2(PIN_NONE), pwmDutyCycle(DEFAULT_PWM_DUTY_CYCLE) {
}

/**
 * 带引脚参数的电机构造函数
 * @param pin1 进料方向控制引脚
 * @param pin2 退料方向控制引脚
 * 保存两个方向引脚，登记扩展器故障与恢复时的关闭电平，先预置关闭电平再配置为输出，占空比使用默认值
 */
Motor::Motor(const int pin1, const int pin2)
    : pin1(pin1), pin2(pin2), pwmDutyCycle(DEFAULT_PWM_DUTY_CYCLE) {
    PCF8575_set_idle_level(pin1, LOW);
    PCF8575_set_idle_level(pin2, LOW);
    digitalWrite_PCF8575(pin1, LOW);
    digitalWrite_PCF8575(pin2, LOW);
    pinMode_PCF8575(pin1, OUTPUT);
    pinMode_PCF8575(pin2, OUTPUT);
    digitalWrite_PCF8575(pin1, LOW);
    digitalWrite_PCF8575(pin2, LOW);
}

/**
 * 重新绑定电机方向引脚
 * @param newPin1 新的进料方向引脚
 * @param newPin2 新的退料方向引脚
 * @param usePwm 是否必须用硬件 PWM 驱动这对方向脚
 * 先停止旧输出并解除 PWM，再以低电平初始化新接线；PWM 绑定失败保持低电平且不可运行
 */
void Motor::setPins(const int newPin1, const int newPin2, const bool usePwm) {
    // 重新绑定前先把旧输出拉低，避免切换配置时留下高电平
    stop();
    if (pwmReady) hal_motor_pwm_end(pin1, pin2);
    pwmReady = false;
    pwmEnabled = usePwm;
    pin1 = newPin1;
    pin2 = newPin2;
    PCF8575_set_idle_level(pin1, LOW);
    PCF8575_set_idle_level(pin2, LOW);
    digitalWrite_PCF8575(pin1, LOW);
    digitalWrite_PCF8575(pin2, LOW);
    pinMode_PCF8575(pin1, OUTPUT);
    pinMode_PCF8575(pin2, OUTPUT);
    digitalWrite_PCF8575(pin1, LOW);
    digitalWrite_PCF8575(pin2, LOW);
    if (pwmEnabled && pin1 != PIN_NONE && pin2 != PIN_NONE) {
        pwmReady = hal_motor_pwm_begin(pin1, pin2);
        if (!pwmReady) stop();
    }
    isStop = true;
    state = "停止";
}

/**
 * 设置电机占空比
 * @param dutyCycle 占空比，范围 0-255
 * 保存后在下一次 PWM 正转时生效；数字输出与 PWM 退料不受影响
 */
void Motor::setDutyCycle(const uint8_t dutyCycle) {
    pwmDutyCycle = constrain(dutyCycle, 0, 255);
}

/**
 * 读取当前占空比
 * @return 当前保存的 0-255 占空比
 * 返回电机对象中记录的占空比
 */
uint8_t Motor::getDutyCycle() const {
    return pwmDutyCycle;
}

/**
 * 互斥驱动 H 桥的一个 PWM 方向
 * @param activePin 本次驱动方向引脚
 * @param inactivePin 必须先关断的相反方向引脚
 * @param duty 本次占空比
 * @param direction 成功时呈现的运行状态
 */
void Motor::drivePwm(const int activePin, const int inactivePin, const uint8_t duty, const char *direction) {
    if (!pwmReady || !duty) {
        stop();
        return;
    }
    if (!hal_motor_pwm_write(inactivePin, 0) || !hal_motor_pwm_write(activePin, duty)) {
        hal_motor_pwm_end(pin1, pin2);
        pwmReady = false;
        stop();
        return;
    }
    isStop = false;
    state = direction;
}

/**
 * 驱动电机正转（进料）
 * 共享 H 桥按占空比驱动；数字输出先关反向并检查扩展芯片，再打开正向，写入故障则停车
 */
void Motor::forward() {
    if (pwmEnabled) return drivePwm(pin1, pin2, pwmDutyCycle, "前进");
    digitalWrite_PCF8575(pin2, LOW);
    if (!motor_pins_ready(pin1, pin2)) {
        stop();
        return;
    }
    digitalWrite_PCF8575(pin1, HIGH);
    if (!motor_pins_ready(pin1, pin2)) {
        stop();
        return;
    }
    isStop = false;
    state = "前进";
}

/**
 * 驱动电机反转（退料）
 * 共享 H 桥使用全速退料；数字输出先关正向并检查扩展芯片，再打开反向，写入故障则停车
 */
void Motor::backward() {
    if (pwmEnabled) return drivePwm(pin2, pin1, DEFAULT_PWM_DUTY_CYCLE, "后退");
    digitalWrite_PCF8575(pin1, LOW);
    if (!motor_pins_ready(pin1, pin2)) {
        stop();
        return;
    }
    digitalWrite_PCF8575(pin2, HIGH);
    if (!motor_pins_ready(pin1, pin2)) {
        stop();
        return;
    }
    isStop = false;
    state = "后退";
}

/**
 * 停止电机
 * 将两个方向的占空比或电平置零；PWM 写入失败时解除绑定并拉低引脚，不再接受运行请求
 */
void Motor::stop() {
    if (pwmReady) {
        const bool stopped1 = hal_motor_pwm_write(pin1, 0);
        const bool stopped2 = hal_motor_pwm_write(pin2, 0);
        if (!stopped1 || !stopped2) {
            hal_motor_pwm_end(pin1, pin2);
            pwmReady = false;
        }
    }
    if (!pwmReady) {
        if (pwmEnabled) {
            pinMode_PCF8575(pin1, OUTPUT);
            pinMode_PCF8575(pin2, OUTPUT);
        }
        digitalWrite_PCF8575(pin1, LOW);
        digitalWrite_PCF8575(pin2, LOW);
    }
    isStop = true;
    state = "停止";
}

/**
 * 查询电机是否停止
 * @return true 表示已停止，false 表示正在转动
 */
bool Motor::getStopState() const {
    return isStop;
}

/**
 * 查询板载 H 桥两个方向的 PWM 是否可用
 * @return 两个方向均已绑定且未发生关断故障时返回 true
 */
bool Motor::isPwmReady() const {
    return pwmReady;
}

/**
 * 获取电机状态文本
 * @return 当前状态字符串（前进/后退/停止）
 */
String Motor::getState() {
    return state;
}
