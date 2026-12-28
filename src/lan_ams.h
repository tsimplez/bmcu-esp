#pragma once

#include <stdint.h>

struct LanAmsStatus {
    bool connected, paired, busy, fault;
    int current_channel, target_channel;
    uint32_t age_ms;
    const char *state;
    const char *error;
};

// 判断是否启用局域网
bool lan_ams_enabled();

// 提供非 ESP32 平台的空轮询入口
void lan_ams_run();

// 查询局域网换料是否占用运动调度
bool lan_ams_busy();

/**
 * 检查局域网电机请求是否属于当前有效步骤
 * @param channel 全局通道编号
 * @return 在线且对应进退料步骤时返回 true
 */
bool lan_ams_motor_allowed(int channel);

/**
 * 从主循环向当前局域网打印机会话提交暂停命令
 * @return 打印通道有效且暂停命令成功入队时返回 true
 * 只在已配对、状态新鲜、正在打印且未换料时发送，不等待打印机应答
 */
int lan_ams_active_channel();

/**
* 查询配对和换料状态
* @return 供网页与有线兼容接口读取的状态快照
*/
LanAmsStatus lan_ams_status();

/**
* 提交人工确认的当前装料通道
* @param channel 全局通道编号，-1 表示未知
* @return 已配对、空闲且通道可用时返回 true
*/
bool lan_ams_request_channel(int channel);

/**
* 提交停止局域网换料的请求
* 网页回调只设置标记，下一次主循环执行停车
*/
bool lan_ams_request_pause();

/**
* 在主循环中取消局域网换料并清空电机队列
*/
void lan_ams_request_cancel();

/**
* 在主循环中处理网络状态、人工请求和换料步骤
* 断线先停车再销毁客户端，重建连接清空旧请求且要求重新确认通道
* 等待配置、WiFi、配对与状态超时仅在变化时记录，重试时记录原因
*/
void lan_ams_cancel();
