#pragma once
#include <Arduino.h>

class Motor {
    int pin1;                    // 进料方向控制引脚
    int pin2;                    // 退料方向控制引脚
    uint8_t pwmDutyCycle = 0;    // 当前 PWM 占空比（0-255），0 表示输出关闭
    bool isStop = true;          // 当前是否处于停止状态
    bool pwmEnabled = false;     // 板载 H 桥必须使用 PWM，失败时不退回常高电平
    bool pwmReady = false;       // 两个方向输出均已绑定
    String state = "停止";       // 供状态接口显示的中文运行状态

    void drivePwm(int activePin, int inactivePin, uint8_t duty, const char *direction);

public:
    Motor();

    Motor(int pin1, int pin2);

    void setPins(int newPin1, int newPin2, bool usePwm = false);

    void setDutyCycle(uint8_t dutyCycle);

    uint8_t getDutyCycle() const;

    void forward();

    void backward();

    void stop();

    bool getStopState() const;

    bool isPwmReady() const;

    String getState();
};
