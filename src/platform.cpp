#include "platform.h"

#include "log_bus.h"
#include "project_presets.h"

#if defined(ARDUINO_ARCH_RP2040) && defined(ARDUINO_ARCH_MBED)
#include <new>
#if defined(BMCU_PICO_CLUTCH_8) && defined(SERIAL_CDC)
#include <USB/PluggableUSBSerial.h>
#endif
#endif

#if defined(ARDUINO_ARCH_ESP32)
#include <esp_heap_caps.h>
#include <nvs.h>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include <soc/soc_caps.h>
#include <memory>
#include <new>
#include "fan_control.h"
#include "PCF8575_PinMap.h"
#include "io_config.h"
#include "settings_storage.h"
#if defined(CONFIG_IDF_TARGET_ESP32C3) && !ARDUINO_USB_CDC_ON_BOOT
#include <esp_log.h>
#include <esp32-hal-uart.h>
#include <freertos/semphr.h>
#include "log_bus.h"
#if defined(BMCU_USB_CDC_AUTO)
#include <driver/usb_serial_jtag.h>
#endif
#endif
#endif

namespace {
#if defined(ARDUINO_ARCH_ESP32)
bool console_enabled = false;
#if defined(CONFIG_IDF_TARGET_ESP32S3)
constexpr int WIFI_STATUS_LED_PIN = 48;
constexpr uint8_t WIFI_STATUS_LED_ACTIVE_LEVEL = LOW;
#else
constexpr uint8_t WIFI_STATUS_LED_ACTIVE_LEVEL = HIGH;
#if defined(ARDUINO_AirM2M_CORE_ESP32C3)
constexpr int WIFI_STATUS_LED_PIN = 12;
constexpr int WIFI_UNUSED_LED_PIN = 13;
#elif defined(LED_BUILTIN)
constexpr int WIFI_STATUS_LED_PIN = LED_BUILTIN;
#else
constexpr int WIFI_STATUS_LED_PIN = PIN_NONE;
#endif
#endif
bool wifi_led_initialized = false;
bool wifi_status_led_available = false;
uint8_t wifi_status_led_output = LOW;
#if defined(ARDUINO_AirM2M_CORE_ESP32C3)
bool wifi_unused_led_available = false;
uint8_t wifi_unused_led_output = LOW;
#endif
auto wifi_led_state = HalWifiLedState::off;
uint32_t wifi_led_state_started = 0;

/**
 * 判断 GPIO 是否被当前接线占用
 * @param pin 要检查的主控 GPIO
 * @return 当前通道、风扇、总线或 I2C 配置使用该 GPIO 时返回 true
 * 未启用通道及 RX/TX 未启用时的 DE 不视为占用
 */
bool wifi_led_pin_in_use(const int pin) {
    if (pin == PIN_NONE) return false;
    if (fan_control_uses_pin(pin)) return true;
    if (io_config_uses_pin(IO_CONFIG, active_channel_count(), pin)) return true;
    if (PCF_SDA == pin || PCF_SCL == pin) return true;
    if (io_config_bus_enabled() &&
        (BUS_RX == pin || BUS_TX == pin || (RS485_MODE == RS485_MODE_DE && BUS_DE == pin))) return true;
    return false;
}

/**
 * 在 GPIO 空闲时按有效电平驱动 LED
 * @param pin 要设置的 LED GPIO
 * @param on 是否点亮 LED
 * @param active_level 点亮 LED 时的 GPIO 电平
 * @param available 记录该 GPIO 上一轮是否空闲
 * @param last_output 记录该 GPIO 上一轮输出电平
 * GPIO 被接线使用时不触碰引脚；首次可用或恢复空闲时重新配置为输出并写入当前状态对应的电平
 */
void wifi_led_write_if_available(const int pin, const bool on, const uint8_t active_level,
                                 bool &available, uint8_t &last_output) {
    if (pin == PIN_NONE || wifi_led_pin_in_use(pin)) {
        available = false;
        return;
    }
    const uint8_t inactive_level = active_level == HIGH ? LOW : HIGH;
    const uint8_t level = on ? active_level : inactive_level;
    if (available && last_output == level) return;
    if (!available) {
        pinMode_PCF8575(pin, OUTPUT);
        available = true;
    }
    digitalWrite_PCF8575(pin, level);
    last_output = level;
}
#if defined(CONFIG_IDF_TARGET_ESP32C3) && !ARDUINO_USB_CDC_ON_BOOT
StaticSemaphore_t console_mutex_storage;
SemaphoreHandle_t console_mutex = nullptr;
vprintf_like_t console_sdk_output = nullptr;
bool console_muted = false, console_reported = false;
#if defined(BMCU_USB_CDC_AUTO)
bool console_usb_enabled = false, console_usb_reported = false;
#endif

/**
 * 丢弃 UART0 被接线占用时的 SDK 控制台输出
 * @param format 日志格式
 * @param args 格式参数
 * @return 零表示未输出任何字符
 */
int console_discard(const char *format, va_list args) {
    (void)format; (void)args;
    return 0;
}

/**
 * 判断一根引脚是否属于指定控制台引脚对
 * @param pin 已保存的 GPIO 编号
 * @param first 控制台的第一根引脚
 * @param second 控制台的第二根引脚
 * @return 与任一控制台引脚相同时返回 true
 */
bool console_pin(const int pin, const int first, const int second) { return pin == first || pin == second; }

/**
 * 判断当前启用接线是否占用指定控制台引脚对
 * @param first 控制台的第一根引脚
 * @param second 控制台的第二根引脚
 * @return 通道、总微动、风扇、I2C 或 BambuBus 使用任一控制台引脚时返回 true
 * 未启用通道和未启用总线的 DE 不占用引脚
 */
bool console_pins_used(const int first, const int second) {
    if (fan_control_uses_pin(first) || fan_control_uses_pin(second)) return true;
    if (io_config_uses_pin(IO_CONFIG, active_channel_count(), first) ||
        io_config_uses_pin(IO_CONFIG, active_channel_count(), second)) return true;
    if (console_pin(IO_CONFIG.switch_pin, first, second)) return true;
    if (PCF_SDA != PIN_NONE && PCF_SCL != PIN_NONE && PCF_SDA != PCF_SCL &&
        (console_pin(PCF_SDA, first, second) || console_pin(PCF_SCL, first, second))) return true;
    if (io_config_bus_enabled() && (console_pin(BUS_RX, first, second) || console_pin(BUS_TX, first, second) ||
        (RS485_MODE == RS485_MODE_DE && console_pin(BUS_DE, first, second)))) return true;
    return false;
}

/**
 * 停用 UART0 并释放控制台引脚
 * 调用方持有控制台互斥锁；暂停 Arduino 和 SDK 输出，不影响网页日志
 */
void console_uart_stop() {
    if (!console_muted) {
        console_sdk_output = esp_log_set_vprintf(console_discard);
        console_muted = true;
    }
    uartSetDebug(nullptr);
    Serial.end();
    console_enabled = false;
    pinMode_PCF8575(20, INPUT);
    pinMode_PCF8575(21, INPUT);
}

#if defined(BMCU_USB_CDC_AUTO)
/**
 * 停用原生 USB 日志并把 GPIO18/19 交回普通接线
 * 调用方持有控制台互斥锁；驱动卸载和引脚释放均由启动或主循环执行
 */
void console_usb_stop() {
    if (console_usb_enabled) usb_serial_jtag_driver_uninstall();
    console_usb_enabled = false;
    hal_prepare_gpio(); // 驱动卸载保留 USB 焊盘状态，须显式关闭后再设置 GPIO
    pinMode_PCF8575(18, INPUT);
    pinMode_PCF8575(19, INPUT);
}
#endif
#endif
#endif
} // namespace

/**
 * 在读取接线配置前准备控制台
 * C3 UART0 先暂停应用、Arduino 和 SDK 输出，合宙同时停用原生 USB 并释放引脚；其他平台沿用原控制台初始化
 * 仅在启动或主循环确认控制台可交接时调用，不影响网页日志，也不改变 ROM/Bootloader 启动输出
 */
void hal_console_prepare() {
#if defined(CONFIG_IDF_TARGET_ESP32C3) && !ARDUINO_USB_CDC_ON_BOOT
    if (!console_mutex) console_mutex = xSemaphoreCreateMutexStatic(&console_mutex_storage);
    xSemaphoreTake(console_mutex, portMAX_DELAY);
    console_uart_stop();
#if defined(BMCU_USB_CDC_AUTO)
    console_usb_stop();
#endif
    xSemaphoreGive(console_mutex);
#else
    hal_console_begin();
#endif
}

/**
 * 根据已加载接线启用或关闭控制台
 * C3 UART0 按 GPIO20/21 占用启停，合宙原生 USB 按 GPIO18/19 占用独立启停，切换与网络任务的日志写入互斥
 * 主循环须在释放旧通道后、绑定新通道前调用；其他环境的固定原生 USB、S3 和 RP2040 保持原输出方式
 */
void hal_console_begin() {
#if defined(CONFIG_IDF_TARGET_ESP32C3) && !ARDUINO_USB_CDC_ON_BOOT
    if (!console_mutex) hal_console_prepare();
    const bool uart_used = console_pins_used(20, 21);
    const bool uart_changed = !console_reported || console_enabled == uart_used;
    xSemaphoreTake(console_mutex, portMAX_DELAY);
    if (uart_used && console_enabled) console_uart_stop();
#if defined(BMCU_USB_CDC_AUTO)
    const bool usb_used = console_pins_used(18, 19);
    const bool usb_changed = !console_usb_reported || console_usb_enabled == usb_used;
    if (usb_used && console_usb_enabled) console_usb_stop();
    if (!usb_used && !console_usb_enabled) {
        pinMode_PCF8575(18, INPUT);
        pinMode_PCF8575(19, INPUT);
        usb_serial_jtag_driver_config_t config = {.tx_buffer_size = 1024, .rx_buffer_size = 128};
        console_usb_enabled = usb_serial_jtag_driver_install(&config) == ESP_OK;
        if (!console_usb_enabled) console_usb_stop();
    }
    console_usb_reported = true;
#endif
    if (!uart_used && !console_enabled) {
        Serial.begin(115200);
        console_enabled = static_cast<bool>(Serial);
        if (console_enabled) {
            Serial.setDebugOutput(true);
            esp_log_set_vprintf(console_sdk_output);
            console_muted = false;
        }
    }
    xSemaphoreGive(console_mutex);
    console_reported = true;
    if (uart_changed) {
        if (uart_used) LOG_MAIN("[system] GPIO20/21 已分配，UART0 控制台已关闭，日志请在网页查看");
        else LOG_MAIN("[system] UART0 控制台%s", console_enabled ? "已启用，GPIO20/21 未被占用" : "初始化失败，日志请在网页查看");
    }
#if defined(BMCU_USB_CDC_AUTO)
    if (usb_changed) {
        if (usb_used) LOG_MAIN("[system] GPIO18/19 已分配，原生 USB 日志已关闭，日志请在网页查看");
        else LOG_MAIN("[system] 原生 USB 日志%s", console_usb_enabled ? "已启用，GPIO18/19 未被占用" : "初始化失败，日志请在网页查看");
    }
#endif
#elif defined(ARDUINO_ARCH_ESP32)
    if (!console_enabled) {
        Serial.begin(115200);
        console_enabled = true;
    }
#endif
}

/**
 * 向当前可用的控制台写入日志
 * @param data 日志字节
 * @param len 字节数
 * C3 跳过被接线占用的控制台，八色离合大板仅走 USB，避免 Mbed 的 stdout 占用 BambuBus UART0
 * 合宙和八色离合大板的 USB 未连接或缓冲已满时丢弃回显，不等待主机，环形日志不受影响
 */
void hal_console_write(const char *data, size_t len) {
#if defined(CONFIG_IDF_TARGET_ESP32C3) && !ARDUINO_USB_CDC_ON_BOOT
    if (!console_mutex) return;
    xSemaphoreTake(console_mutex, portMAX_DELAY);
    if (console_enabled) Serial.write(reinterpret_cast<const uint8_t *>(data), len);
#if defined(BMCU_USB_CDC_AUTO)
    if (console_usb_enabled && usb_serial_jtag_is_connected()) usb_serial_jtag_write_bytes(data, len, 0);
#endif
    xSemaphoreGive(console_mutex);
#elif defined(ARDUINO_ARCH_ESP32)
    if (console_enabled) Serial.write(reinterpret_cast<const uint8_t *>(data), len);
#elif defined(ARDUINO_ARCH_RP2040) && defined(BMCU_PICO_CLUTCH_8)
#if defined(ARDUINO_ARCH_MBED) && defined(SERIAL_CDC)
    // Mbed 的 send_nb 只复制当前可容纳的字节，接口未将源缓冲区声明为 const
    uint32_t sent = 0;
    _SerialUSB.send_nb(reinterpret_cast<uint8_t *>(const_cast<char *>(data)), len, &sent);
#endif
#else
    fwrite(data, 1, len, stdout);
#endif
}

/**
 * 初始化支持平台的 WiFi 指示灯
 * 合宙 C3 使用高电平点亮的 GPIO12，并熄灭空闲的 GPIO13；S3 使用低电平点亮的 GPIO48，其他板型使用高电平点亮的 LED_BUILTIN
 */
void hal_wifi_led_init() {
#if defined(ARDUINO_ARCH_ESP32)
    wifi_led_initialized = true;
    wifi_led_state = HalWifiLedState::off;
    wifi_led_state_started = millis();
    wifi_status_led_available = false;
    wifi_status_led_output = LOW;
#if defined(ARDUINO_AirM2M_CORE_ESP32C3)
    wifi_unused_led_available = false;
    wifi_unused_led_output = LOW;
    wifi_led_write_if_available(WIFI_UNUSED_LED_PIN, false, HIGH, wifi_unused_led_available, wifi_unused_led_output);
#endif
    wifi_led_write_if_available(WIFI_STATUS_LED_PIN, false, WIFI_STATUS_LED_ACTIVE_LEVEL,
                                wifi_status_led_available, wifi_status_led_output);
#endif
}

/**
 * 按 WiFi 状态更新当前 ESP32 板型的 WiFi 指示灯
 * @param state 当前 WiFi 状态
 * 所有 ESP32 共用配网慢闪、连接快闪、失败双闪和连接常亮，输出电平由板型决定，被接线占用时不驱动
 */
void hal_wifi_led_run(const HalWifiLedState state) {
#if defined(ARDUINO_ARCH_ESP32)
    if (!wifi_led_initialized) hal_wifi_led_init();
    const uint32_t now = millis();
    if (state != wifi_led_state) {
        wifi_led_state = state;
        wifi_led_state_started = now;
    }

    bool status_led_on = false;
    const uint32_t elapsed = now - wifi_led_state_started;
    switch (state) {
    case HalWifiLedState::configuring:
        status_led_on = elapsed % 1000 < 500;
        break;
    case HalWifiLedState::connecting:
        status_led_on = elapsed % 400 < 200;
        break;
    case HalWifiLedState::retry_wait: {
        const uint32_t phase = elapsed % 2000;
        status_led_on = phase < 150 || (phase >= 300 && phase < 450);
        break;
    }
    case HalWifiLedState::connected:
        status_led_on = true;
        break;
    case HalWifiLedState::off:
        break;
    }

    wifi_led_write_if_available(WIFI_STATUS_LED_PIN, status_led_on, WIFI_STATUS_LED_ACTIVE_LEVEL,
                                wifi_status_led_available, wifi_status_led_output);
#if defined(ARDUINO_AirM2M_CORE_ESP32C3)
    wifi_led_write_if_available(WIFI_UNUSED_LED_PIN, false, HIGH, wifi_unused_led_available, wifi_unused_led_output);
#endif
#else
    (void)state;
#endif
}

/**
 * 判断两根可用 GPIO 能否分别用作同一 I2C 控制器的 SDA 和 SCL
 * @param sda 已检查可用性的 SDA 引脚
 * @param scl 已检查可用性的 SCL 引脚
 * @return true 表示当前平台的 Wire 支持该复用组合
 * RP2040 的 MbedI2C 按引脚选择 I2C0 或 I2C1，其他 RP2040 内核沿用 Wire 的 I2C0
 */
bool hal_i2c_pins_compatible(const int sda, const int scl) {
#if defined(ARDUINO_ARCH_RP2040) && defined(ARDUINO_ARCH_MBED)
    return sda % 2 == 0 && scl % 4 == sda % 4 + 1;
#elif defined(ARDUINO_ARCH_RP2040)
    return sda % 4 == 0 && scl % 4 == 1;
#else
    return sda != scl;
#endif
}

/**
 * 按配置引脚初始化共享 I2C 总线
 * @param sda 已通过接线校验的 SDA 引脚
 * @param scl 已通过接线校验的 SCL 引脚
 * @return true 表示初始化完成并设置为 400kHz
 * Mbed 只能在构造时指定引脚；先释放旧驱动，再原址重建 Wire，保持 PCF8575 等持有的指针有效
 * 仅由主循环在没有 I2C 传输时调用
 */
bool hal_i2c_begin(const int sda, const int scl) {
#if defined(ARDUINO_ARCH_ESP32)
    if (!Wire.begin(sda, scl)) return false;
#elif defined(ARDUINO_ARCH_RP2040) && defined(ARDUINO_ARCH_MBED)
    Wire.end();
    Wire.~MbedI2C();
    new (&Wire) MbedI2C(sda, scl);
    Wire.begin();
#elif defined(ARDUINO_ARCH_RP2040)
    if (!Wire.setSDA(sda) || !Wire.setSCL(scl)) return false;
    Wire.begin();
#else
    return false;
#endif
    Wire.setClock(400000);
    return true;
}

/**
 * 查询主控 GPIO 的固定保留用途，供接线校验和网页共用
 * @param pin 主控 GPIO 编号
 * @return 固定占用的外设名称，未保留时返回 nullptr；自动让出引脚的控制台不算固定占用
 */
const char *hal_gpio_reserved_reason(const int pin) {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    if (pin == 11) return "VDD_SPI";
    if (pin >= 14 && pin <= 17) return "Flash";
#if ARDUINO_USB_CDC_ON_BOOT
    if (pin == 18 || pin == 19) return "USB";
#endif
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
    if (pin >= 26 && pin <= 37) return "Flash/PSRAM";
    if (pin == 19 || pin == 20) return "USB";
    if (pin == 43 || pin == 44) return "UART0";
#else
    (void)pin;
#endif
    return nullptr;
}

/**
 * 判断主控引脚是否支持霍尔模拟采样
 * @param pin 主控 GPIO 编号
 * @return true 表示具有当前方案支持的 ADC 输入
 * ESP32 仅使用 ADC1，C3 排除 ADC2 的 GPIO5；保留脚和其他功能占用由接线层继续检查
 */
bool hal_adc_pin_available(const int pin) {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    return pin >= 0 && pin <= 4;
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
    return pin >= 1 && pin <= 10;
#elif defined(ARDUINO_ARCH_RP2040)
    return pin >= 26 && pin <= 29;
#else
    return false;
#endif
}

/**
 * 初始化一个霍尔 ADC 输入
 * @param pin 已通过整组接线校验的 GPIO 编号
 * @return true 表示引脚支持 ADC 并已设置采样参数
 * 在主循环应用接线时设置十二位分辨率和最高衰减默认值，供首次读取时初始化 ADC
 * Arduino 3 的单引脚衰减接口要求通道已初始化，因此这里统一设置默认值且不额外触发转换
 */
bool hal_adc_prepare(const int pin) {
    if (!hal_adc_pin_available(pin)) return false;
    analogReadResolution(12);
#if defined(ARDUINO_ARCH_ESP32)
    analogSetAttenuation(ADC_11db);
#endif
    return true;
}

/**
 * 读取一次霍尔 ADC 原始值
 * @param pin 已初始化的主控 ADC 引脚
 * @param raw 输出十二位原始值，范围零到四千零九十五
 * @return true 表示引脚和读数有效，无法判断模拟传感器是否实际接入
 */
bool hal_adc_read(const int pin, uint16_t &raw) {
    if (!hal_adc_pin_available(pin)) return false;
    const int value = analogRead(pin);
    if (value < 0 || value > 4095) return false;
    raw = static_cast<uint16_t>(value);
    return true;
}

/**
 * 生成本次启动的霍尔历史标识
 * @return 非零标识，用于使网页丢弃重启前的增量游标
 * ESP32 使用硬件随机源；没有网页的 RP2040 使用芯片标识和启动时刻混合
 */
uint32_t hal_hall_epoch() {
#if defined(ARDUINO_ARCH_ESP32)
    const uint32_t epoch = esp_random();
#else
    const uint64_t id = hal_get_device_id();
    const uint32_t epoch = static_cast<uint32_t>(id) ^ static_cast<uint32_t>(id >> 32) ^ micros();
#endif
    return epoch ? epoch : 1;
}

/**
 * 获取项目预设使用的芯片标识
 * @return 与项目表 target 字段对应的标识
 * 板型差异留在平台层，网页只消费兼容项目列表
 */
const char *hal_project_target() {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    return "esp32c3";
#elif defined(ARDUINO_ARCH_ESP32)
    return "esp32s3";
#else
    return "pico";
#endif
}

/**
 * 获取平台默认项目接线
 * @return 生命周期覆盖整个固件运行期的默认预设
 * C3 和八色离合大板直接复用预设，普通 Pico 和 S3 由默认电机和微动数组生成接线及通道数
 */
const ProjectPreset &hal_default_project_preset() {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    return PROJECT_PRESETS[0];
#elif defined(ARDUINO_ARCH_RP2040) && defined(BMCU_PICO_CLUTCH_8)
    return PICO_CLUTCH_8;
#else
    static constexpr int motors[IO_CONFIG_MAX_CHANNELS][2] = {
        MOTOR_PINS_1_4, MOTOR_PINS_5_8, MOTOR_PINS_9_12, MOTOR_PINS_13_16};
    static constexpr int switches[IO_CONFIG_MAX_CHANNELS] = {
        MSW_PINS_1_4, MSW_PINS_5_8, MSW_PINS_9_12, MSW_PINS_13_16};
    static const ProjectPreset preset = {"", "平台默认", hal_project_target(), DEFAULT_AMS_COUNT,
        {PIN_BUS_RX, PIN_BUS_TX, PIN_BUS_DE, DEFAULT_RS485_MODE, PIN_NONE, PIN_NONE},
        {motors, switches}};
    return preset;
#endif
}

#if defined(ARDUINO_ARCH_RP2040)
#include <malloc.h>
#include <hardware/flash.h>
#endif

// ============================================================
// 非易失存储实现
// ============================================================

/**
 * 读取芯片唯一 ID
 * @return 64 位设备唯一标识；平台不支持时返回 0
 * ESP32 读取 eFuse MAC，RP2040 读取 Flash 唯一 ID，供序列号生成使用
 */
uint64_t hal_get_device_id() {
#if defined(ARDUINO_ARCH_ESP32)
    return ESP.getEfuseMac();
#elif defined(ARDUINO_ARCH_RP2040)
    uint8_t id[8] = {};
    flash_get_unique_id(id);
    uint64_t value = 0;
    for (size_t i = 0; i < sizeof(id); i++) value = (value << 8) | id[i];
    return value;
#else
    return 0;
#endif
}

/**
 * 打印当前堆内存统计
 * ESP32 使用 heap_caps_print_heap_info 输出内部堆摘要，RP2040 读取标准堆剩余空间
 * 每 3 秒由主循环调用，ESP32 输出走控制台而非网页日志
 */
void hal_print_heap_info() {
#if defined(ARDUINO_ARCH_ESP32)
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#elif defined(ARDUINO_ARCH_RP2040)
    const auto info = mallinfo();
    LOG_MAIN("[system] 堆内存: free=%lu", static_cast<unsigned long>(info.fordblks));
#else
    LOG_MAIN("[system] 堆内存: 不可用");
#endif
}

#if defined(ARDUINO_ARCH_ESP32)

#include <Preferences.h>

// NVS 键值存储；未写入过时返回全 0xFF，与空片 Flash 语义一致，
// 上层原有的 magic / checksum 校验逻辑无需改动
/**
 * 把存储区域映射为 NVS 命名空间
 * @param region HAL_REGION_SETTINGS 或 HAL_REGION_FILAMENT
 * @return 对应的 NVS 命名空间名称
 * ESP32 平台用于区分设置记录和耗材记录两个存储区域
 */
static const char *region_ns(int region) {
    return region == HAL_REGION_SETTINGS ? "settings" : "filament";
}

/**
 * 查询 NVS 记录的实际长度
 * @param region 设置或耗材存储区域
 * @return blob 字节数；区域不可读取时返回 UINT32_MAX，缺少记录时返回零
 * 用于先识别历史布局再按原长度读取，不截断或拼接记录
 */
uint32_t hal_storage_size(const int region) {
    nvs_handle_t handle;
    const esp_err_t opened = nvs_open(region_ns(region), NVS_READONLY, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) return 0;
    if (opened != ESP_OK) return UINT32_MAX;
    size_t length = 0;
    const esp_err_t read = nvs_get_blob(handle, "blob", nullptr, &length);
    nvs_close(handle);
    if (read == ESP_ERR_NVS_NOT_FOUND) return 0;
    return read == ESP_OK ? static_cast<uint32_t>(length) : UINT32_MAX;
}

/**
 * 从 NVS 读取二进制记录
 * @param region 存储区域
 * @param buf 输出缓冲区
 * @param len 期望读取的字节数
 * ESP32 只读取长度完全匹配的 blob；缺失、长度错误或读取不完整时返回全 0xFF
 */
void hal_storage_read(const int region, void *buf, const uint32_t len) {
    if (!buf || !len) return;
    memset(buf, 0xFF, len);
    if (Preferences nvs; nvs.begin(region_ns(region), true)) {
        // 不拼接或截断记录；上层继续校验当前格式标识与完整 CRC32
        if (const size_t stored_len = nvs.getBytesLength("blob"); stored_len == len && nvs.getBytes("blob", buf, len) != len)
            memset(buf, 0xFF, len);
        nvs.end();
    }
}

/**
 * 写入二进制记录到 NVS
 * @param region 存储区域
 * @param buf 待写入数据
 * @param len 数据长度
 * @return 是否完整写入
 * ESP32 实现：把整块数据写入 NVS 的 blob 键
 */
bool hal_storage_write(const int region, const void *buf, const uint32_t len) {
    if (!buf || !len) return false;
    Preferences nvs;
    if (!nvs.begin(region_ns(region), false)) return false;
    const size_t written = nvs.putBytes("blob", buf, len);
    nvs.end();
    return written == len;
}

/**
 * 更新 ESP32 设置记录并校验实际落盘的内容
 * @param data 待写入的完整记录
 * @param len 记录的字节数
 * @return 提交及回读均成功时返回 true
 * 写入前保留原始字节，校验失败时尝试恢复原记录或空键
 */
bool hal_settings_write_verified(const void *data, const uint32_t len) {
    nvs_handle_t handle;
    if (!data || !len || nvs_open(region_ns(HAL_REGION_SETTINGS), NVS_READWRITE, &handle) != ESP_OK) return false;
    size_t previous_len = 0;
    const esp_err_t lookup = nvs_get_blob(handle, "blob", nullptr, &previous_len);
    const bool empty = lookup == ESP_ERR_NVS_NOT_FOUND;
    bool verified = false;
    if (empty || lookup == ESP_OK) {
        const std::unique_ptr<uint8_t[]> previous(empty ? nullptr : new (std::nothrow) uint8_t[previous_len]);
        const std::unique_ptr<uint8_t[]> readback(new (std::nothrow) uint8_t[len]);
        if (readback && (empty || (previous && nvs_get_blob(handle, "blob", previous.get(), &previous_len) == ESP_OK))) {
            const esp_err_t written = nvs_set_blob(handle, "blob", data, len);
            size_t read_len = len;
            verified = written == ESP_OK && nvs_commit(handle) == ESP_OK &&
                nvs_get_blob(handle, "blob", readback.get(), &read_len) == ESP_OK &&
                read_len == len && memcmp(data, readback.get(), len) == 0;
            if (!verified && (written == ESP_OK || written == ESP_ERR_NVS_REMOVE_FAILED)) {
                const esp_err_t restored = empty ? nvs_erase_key(handle, "blob") :
                    nvs_set_blob(handle, "blob", previous.get(), previous_len);
                if (restored != ESP_OK || nvs_commit(handle) != ESP_OK)
                    LOG_MAIN("[settings] 写入校验失败，无法恢复原始记录");
            }
        }
    }
    nvs_close(handle);
    return verified;
}

/**
 * 判断 ESP32 的一根主控引脚能否输出
 * @param pin GPIO 编号
 * @return 芯片支持数字输出时返回 true
 * 板级保留脚和当前接线占用由接线层校验
 */
bool hal_fan_gpio_output_available(const int pin) {
    return GPIO_IS_VALID_OUTPUT_GPIO(pin);
}

/**
 * 在启用 GPIO 输出前设置关闭时的锁存电平
 * @param pin 已通过接线校验的主控 GPIO
 * @param idle 关闭风扇时的电平
 */
void hal_fan_prepare_gpio_output(const uint8_t pin, const uint8_t idle) {
    gpio_set_level(static_cast<gpio_num_t>(pin), idle);
}

/**
 * 获取本板型风扇可用的 LEDC 低速通道数量
 * @return 芯片提供的独立硬件通道数
 */
uint8_t hal_fan_pwm_capacity() { return SOC_LEDC_CHANNEL_NUM; }

/**
 * 初始化标准四线风扇的 25 kHz PWM 输出
 * @param pin 主控 GPIO
 * @param channel 独立 LEDC 通道
 * @param active_high true 表示输出使用正常极性，false 表示信号反相
 * @return 共享定时器和指定通道初始化成功时返回 true
 * 路由输出前设零占空比和极性，避免低有效驱动在初始化时转为全速
 */
bool hal_fan_pwm_init(const uint8_t pin, const uint8_t channel, const bool active_high) {
    static bool timer_ready = false;
    if (!timer_ready) {
        ledc_timer_config_t timer{};
        timer.speed_mode = LEDC_LOW_SPEED_MODE;
        timer.duty_resolution = LEDC_TIMER_8_BIT;
        timer.timer_num = LEDC_TIMER_0;
        timer.freq_hz = 25000;
        timer.clk_cfg = LEDC_AUTO_CLK;
        timer_ready = ledc_timer_config(&timer) == ESP_OK;
    }
    if (!timer_ready) return false;

    ledc_channel_config_t config{};
    config.gpio_num = pin;
    config.speed_mode = LEDC_LOW_SPEED_MODE;
    config.channel = static_cast<ledc_channel_t>(channel);
    config.timer_sel = LEDC_TIMER_0;
    config.flags.output_invert = !active_high;
    return ledc_channel_config(&config) == ESP_OK;
}

/**
 * 写入一路硬件 PWM 的工作占空比
 * @param channel 已初始化的 LEDC 通道
 * @param duty 逻辑占空比，范围 0～100
 * @return 占空比设置并应用成功时返回 true
 */
bool hal_fan_pwm_write(const uint8_t channel, const uint8_t duty) {
    const auto ledc = static_cast<ledc_channel_t>(channel);
    return ledc_set_duty(LEDC_LOW_SPEED_MODE, ledc, (duty * 256u + 50u) / 100u) == ESP_OK &&
           ledc_update_duty(LEDC_LOW_SPEED_MODE, ledc) == ESP_OK;
}

#else

// RP2040 直接操作 Flash：程序占用前 1MB，数据放在其后
#define FLASH_OFFSET_SETTINGS (1024 * 1024)
#define FLASH_OFFSET_FILAMENT (1536 * 1024)

/**
 * 查询 RP2040 固定记录区的容量
 * @param region 设置或耗材区域
 * @return 一个 Flash 扇区的字节数
 * Flash 不保存实际记录长度，由上层按格式和 CRC 识别，并验证全 0xFF 尾部
 */
uint32_t hal_storage_size(const int region) {
    (void)region;
    return FLASH_SECTOR_SIZE;
}

/**
 * 从 RP2040 Flash 读取数据
 * @param region 存储区域
 * @param buf 输出缓冲区
 * @param len 读取长度
 * RP2040 实现：从 XIP 映射的固定 Flash 偏移直接复制设置或耗材记录
 */
void hal_storage_read(int region, void *buf, uint32_t len) {
    if (!buf || !len) return;
    uint32_t off = (region == HAL_REGION_SETTINGS) ? FLASH_OFFSET_SETTINGS : FLASH_OFFSET_FILAMENT;
    memcpy(buf, (const void *)(XIP_BASE + off), len);
}

/**
 * 写入数据到 RP2040 Flash
 * @param region 存储区域
 * @param buf 待写入数据
 * @param len 数据长度
 * @return 写入后回读是否一致
 * RP2040 实现：先擦除整个扇区，再按 256 字节对齐写入，最后回读校验
 */
bool hal_storage_write(int region, const void *buf, uint32_t len) {
    // 准备缓冲区（必须是Flash页大小的倍数，256字节对齐）
    static uint8_t page[FLASH_SECTOR_SIZE] __attribute__((aligned(256)));
    if (!buf || !len || len > sizeof(page)) return false;

    uint32_t off = (region == HAL_REGION_SETTINGS) ? FLASH_OFFSET_SETTINGS : FLASH_OFFSET_FILAMENT;
    uint32_t count = (len + 255u) & ~255u;  // flash_range_program 要求 256 字节对齐

    // 复制设置数据到缓冲区开头
    memcpy(page, buf, len);

    // 将写入范围的剩余字节填充为 0xFF
    memset(page + len, 0xFF, count - len);

    // 禁用中断并保存状态
    uint32_t primask = __get_PRIMASK();
    __disable_irq();

    // 擦除扇区
    flash_range_erase(off, FLASH_SECTOR_SIZE);

    // 写入数据
    flash_range_program(off, page, count);

    // 恢复中断状态
    __set_PRIMASK(primask);

    return memcmp((const void *)(XIP_BASE + off), page, count) == 0;
}

#endif
