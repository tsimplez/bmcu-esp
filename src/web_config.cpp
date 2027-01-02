#include "web_config.h"

#if defined(ARDUINO_ARCH_ESP32)

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <mdns.h>
#include <Preferences.h>
// 两套 HTTP 服务各自定义 HTTP_ANY，包含 SDK 头文件后恢复 Arduino 宏
#pragma push_macro("HTTP_ANY")
#undef HTTP_ANY
#include <esp_http_server.h>
#pragma pop_macro("HTTP_ANY")
#include <esp_random.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <ArduinoJson.h>
#include "json_utils.h"
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <lwip/sockets.h>
#include <new>
#include <memory>
#include <initializer_list>
#include <utility>

#include "log_bus.h"
#include "platform.h"
#include "settings_storage.h"
#include "project_presets.h"
#include "BMCU.h"
#include "BambuBus.h"
#include "version.h"
#include "i2c_bus.h"
#include "env_sensor.h"
#include "fan_control.h"
#include "hall_sensor.h"
#include "lan_ams.h"
#include "PCF8575_PinMap.h"
#include "home_assistant.h"
#include "ota.h"
#include "str_utils.h"
#include <web_page_gzip.h>

static WebServer   server(80);
// 配网热点模式下的 DNS 服务，把所有域名解析到设备自身以触发配置页
static DNSServer   dns;
// NVS 访问对象，保存 WiFi 设置与网页项目名
static Preferences wprefs;

static bool ap_mode = false;
static bool settings_restart_pending = false;
static uint32_t fans_revision = 0;

/**
 * 检查是否允许维护操作
 * @return true 表示当前可以执行配置、重启或升级
 * 调用 BMCU_can_maintain()；不满足时直接向客户端发送 409 响应
 */
bool web_config_maintenance_required() {
    if (BMCU_can_maintain()) return true;
    server.send(409, "application/json",
                "{\"ok\":false,\"msg\":\"请先停止所有电机运动并结束局域网换料\"}");
    return false;
}

#define WIFI_NS         "wifi"     // NVS 中 WiFi 设置与网页项目名的命名空间
static constexpr char PROJECT_NAME_KEY[] = "project_name";
static constexpr char DEFAULT_PROJECT_NAME[] = "团子 BMCU";
static constexpr size_t PROJECT_NAME_MAX = 128; // UTF-8 字节数，不含 NUL
static char project_name[PROJECT_NAME_MAX + 1] = {};

// ------------------------------ mDNS start ------------------------------

#define DEFAULT_MDNS_NAME "bmcu"   // 默认 mDNS 主机名
#define MDNS_NAME_MAX   32         // mDNS 主机名最大长度
// 已配置的 mDNS 主机名（不含 .local 后缀），自动避让重名不覆盖此配置
static char     mdns_name[MDNS_NAME_MAX + 1] = DEFAULT_MDNS_NAME;
// mDNS 协议栈当前使用的名称，重名时自动追加或递增 -2、-3 等编号
static char     mdns_active_name[MDNS_NAME_BUF_LEN] = {};
// mDNS 服务是否已成功启动
static bool     mdns_started = false;

/**
 * 保存 mDNS 名称
 * @param name 已规范化的 mDNS 主机名
 * @return true 表示写入成功
 * 把名称写入 NVS 的 wifi 命名空间，成功后同步更新内存中的名称
 */
static bool save_mdns_name(const String &name) {
    bool saved = false;
    if (wprefs.begin(WIFI_NS, false)) {
        saved = wprefs.putString("mdns", name) == name.length();
        wprefs.end();
    }
    if (saved) copy_str(mdns_name, sizeof(mdns_name), name.c_str());
    return saved;
}

/**
 * 校验 mDNS 主机名格式
 * @param name 待校验的主机名
 * @return true 表示名称合法
 * 只允许 1-32 位字母、数字和连字符，且首尾不能是连字符
 */
static bool mdns_name_valid(const char *name) {
    if (!name) return false;
    const size_t length = strlen(name);
    if (length == 0 || length > MDNS_NAME_MAX) return false;
    if (name[0] == '-' || name[length - 1] == '-') return false;
    for (size_t i = 0; i < length; i++) {
        if (const char c = name[i]; !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                      (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return true;
}

/**
 * 规范化 mDNS 主机名
 * @param raw 用户输入或存储中的原始名称
 * @param out 输出的规范名称
 * @return true 表示名称合法
 * 去除空白和可选的 .local 后缀并转为小写，再用 mdns_name_valid() 校验
 */
static bool normalize_mdns_name(const String &raw, String &out) {
    String name = raw;
    name.trim();
    name.toLowerCase();
    if (name.endsWith(".local")) name.remove(name.length() - 6);
    name.trim();
    if (!mdns_name_valid(name.c_str())) return false;
    out = name;
    return true;
}

/**
 * 同步 mDNS 协议栈实际使用的主机名
 * 每秒按 HA 配置发布或撤回通道发现服务，并跟随协议栈的重名自动编号；离线时清空地址，不改写 NVS
 */
static void sync_mdns_name() {
    if (!mdns_started || ap_mode || WiFi.status() != WL_CONNECTED) {
        mdns_active_name[0] = 0;
        return;
    }

    static uint32_t last_check = 0;
    const uint32_t now = millis();
    if (now - last_check < 1000) return;
    last_check = now;

    home_assistant_sync_mdns();

    char actual[MDNS_NAME_BUF_LEN] = {};
    if (mdns_hostname_get(actual) != ESP_OK || !actual[0]) return;
    if (strcmp(actual, mdns_active_name) == 0) return;
    copy_str(mdns_active_name, sizeof(mdns_active_name), actual);
    if (strcmp(actual, mdns_name) != 0)
        LOG_MAIN("[web] mDNS 重名自动避让：%s -> %s", mdns_name, actual);
    LOG_MAIN("[web] mDNS 当前访问地址：http://%s.local/", actual);
}

/**
 * 启动或重载 mDNS 服务
 * @return true 表示 mDNS 已启动，名称冲突检测由协议栈异步完成
 * 使用配置名称发布 HTTP 服务；重名时由协议栈自动编号，主循环同步实际名称供网页和日志显示
 */
static bool start_mdns() {
    mdns_started = false;
    home_assistant_reset_mdns();
    mdns_active_name[0] = 0;
    MDNS.end();
    if (!MDNS.begin(mdns_name)) {
        MDNS.end();
        LOG_MAIN("[web] mDNS 启动失败：%s.local", mdns_name);
        return false;
    }
    MDNS.addService("http", "tcp", 80);
    mdns_started = true;
    LOG_MAIN("[web] mDNS 正在检测名称：%s.local，重名时自动递增编号", mdns_name);
    return true;
}

/**
 * 处理 mDNS 名称保存请求
 * 校验并写入 WiFi NVS；STA 在线时重载 mDNS 并异步检测重名，实际地址由状态接口更新，AP 模式下联网后生效
 */
static void handle_mdns_save() {
    String normalized;
    if (!normalize_mdns_name(server.arg("mdns"), normalized)) {
        server.send(400, "application/json",
                    "{\"ok\":false,\"msg\":\"mDNS 名称仅支持 1-32 位字母、数字和连字符，且首尾不能是连字符\"}");
        return;
    }
    if (!save_mdns_name(normalized)) {
        server.send(500, "application/json", "{\"ok\":false,\"msg\":\"mDNS 名称保存失败，请重试\"}");
        return;
    }

    const bool active = !ap_mode && WiFi.status() == WL_CONNECTED;
    const bool started = !active || start_mdns();
    const String url = mdns_active_name[0] ? "http://" + String(mdns_active_name) + ".local/" : "";
    const String msg = active
        ? (started ? "mDNS 名称已保存，正在检测重名，请查看下方当前访问地址" : "mDNS 名称已保存，但服务启动失败，请重启设备")
        : "mDNS 名称已保存，联网后生效";
    JsonDocument doc;
    doc["ok"] = true;
    doc["mdns"] = normalized;
    doc["mdns_active"] = mdns_active_name;
    doc["url"] = url;
    doc["msg"] = msg;
    String body;
    Json::write(doc, body);
    server.send(200, "application/json", body);
}

// ------------------------------ mDNS end ------------------------------

// ------------------------------ wifi start ------------------------------
#define STA_TIMEOUT_MS  15000      // 连接路由器超时（毫秒）
#define STA_RETRY_MS    30000      // 连接失败后再次尝试的间隔（毫秒）

#define AP_SSID_PREFIX  "BMCU"     // 配网热点名前缀
#define AP_PASS         "" // 配网热点密码（至少 8 位）
static constexpr char WIFI_LED_KEY[] = "led_enabled";
// 是否显示 WiFi 灯效，旧配置默认开启
static bool     wifi_led_enabled = true;
enum { ST_IDLE = 0, ST_CONNECTING, ST_RETRY_WAIT };
// WiFi 连接状态：ST_IDLE=未配置/已连接，ST_CONNECTING=正在连接，ST_RETRY_WAIT=等待重试
static int      wifi_state = ST_IDLE;
// 本次 STA 连接的超时截止时间（millis），超过后保持配网热点并等待重试
static uint32_t connect_deadline = 0;
// 下次重连已保存网络的时间（millis），仅 ST_RETRY_WAIT 状态使用
static uint32_t retry_deadline = 0;

// 首次提交的新 WiFi 凭据失败后，短暂双闪提示再恢复配网慢闪
static uint32_t wifi_failure_led_deadline = 0;
static bool     wifi_failure_led_active = false;
// 已保存的路由器 SSID（最多 63 个可见字符 + NUL）
static char     sta_ssid[64] = {};
// 已保存的路由器密码
static char     sta_pass[64] = {};

// 根据芯片 ID 生成的配网热点名，例如 BMCU_1A2B3C
static char     ap_ssid[16] = {};

/**
 * 生成带芯片唯一 ID 的配网热点名
 * @return 指向静态 SSID 缓冲区的指针
 * 取芯片 64 位唯一 ID 的低 24 位格式化为 6 位大写十六进制，拼成 BMCU_XXXXXX
 */
static const char *build_ap_ssid() {
    const auto suffix = static_cast<uint32_t>(hal_get_device_id() & 0xFFFFFFULL);
    snprintf(ap_ssid, sizeof(ap_ssid), "%s_%06lX", AP_SSID_PREFIX,
             static_cast<unsigned long>(suffix));
    return ap_ssid;
}

// ============================================================
// WiFi 设置与网页项目名（NVS 独立命名空间 "wifi"）
// ============================================================
/**
 * 校验项目名的 UTF-8 编码，拒绝 ASCII 控制字符
 * @param name 已保证长度和 NUL 结尾的字符串，允许空串
 * @return 编码与字符均有效时返回 true
 */
static bool valid_project_name(const char *name) {
    for (auto *p = reinterpret_cast<const uint8_t *>(name); *p;) {
        const uint8_t lead = *p++;
        if (lead < 0x20 || lead == 0x7f) return false;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        // 排除过长编码、代理项与超出 Unicode 上限的码位
        if ((lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
            (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90)) return false;
        const int trailing = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        for (int i = 0; i < trailing; ++i)
            if ((*p++ & 0xc0) != 0x80) return false;
    }
    return true;
}

/**
 * 读取已保存的 WiFi 设置与网页项目名
 * 从 NVS 读取 SSID、密码、mDNS 名称、指示灯开关与项目名，无有效名称时使用默认名称，旧配置默认开启指示灯
 */
static void load_wifi_settings() {
    sta_ssid[0] = sta_pass[0] = 0;
    copy_str(mdns_name, sizeof(mdns_name), DEFAULT_MDNS_NAME);
    copy_str(project_name, sizeof(project_name), DEFAULT_PROJECT_NAME);
    wifi_led_enabled = true;
    if (!wprefs.begin(WIFI_NS, true)) return;
    wprefs.getString("ssid", sta_ssid, sizeof(sta_ssid));
    wprefs.getString("pass", sta_pass, sizeof(sta_pass));
    char stored_mdns[MDNS_NAME_MAX + 1] = {};
    wprefs.getString("mdns", stored_mdns, sizeof(stored_mdns));
    wifi_led_enabled = wprefs.getUChar(WIFI_LED_KEY, 1) != 0;
    char stored_name[sizeof(project_name)] = {};
    if (wprefs.isKey(PROJECT_NAME_KEY) && wprefs.getString(PROJECT_NAME_KEY, stored_name, sizeof(stored_name)) &&
        stored_name[0] && valid_project_name(stored_name))
        copy_str(project_name, sizeof(project_name), stored_name);
    wprefs.end();

    String normalized;
    if (normalize_mdns_name(String(stored_mdns), normalized))
        copy_str(mdns_name, sizeof(mdns_name), normalized.c_str());
}

/**
 * 保存 WiFi 凭据
 * @param ssid WiFi 名称
 * @param pass WiFi 密码
 * 写入 NVS 并同步更新内存中的 SSID/密码
 */
static void save_wifi_creds(const char *ssid, const char *pass) {
    if (wprefs.begin(WIFI_NS, false)) {
        wprefs.putString("ssid", ssid);
        wprefs.putString("pass", pass);
        wprefs.end();
    }
    copy_str(sta_ssid, sizeof(sta_ssid), ssid);
    copy_str(sta_pass, sizeof(sta_pass), pass);
}

/**
 * 保存 WiFi 指示灯开关
 * @param enabled 是否启用指示灯
 * @return true 表示已保存或设置值未变化
 * 写入 NVS 独立键并回读验证，成功后才更新运行中的开关
 */
static bool save_wifi_led_enabled(const bool enabled) {
    if (enabled == wifi_led_enabled) return true;
    if (!wprefs.begin(WIFI_NS, false)) return false;
    const uint8_t value = enabled ? 1 : 0;
    const bool saved = wprefs.putUChar(WIFI_LED_KEY, value) == sizeof(value) &&
                       wprefs.getUChar(WIFI_LED_KEY, 0xff) == value;
    wprefs.end();
    if (saved) wifi_led_enabled = enabled;
    return saved;
}

/**
 * 写入独立的项目名键并回读核对
 * @param name 非空且已校验的项目名
 * @return 名称未变化或保存成功时返回 true
 * 保存失败时尝试恢复上次确认的名称，运行期名称仅在成功后更新
 */
static bool save_project_name(const char *name) {
    if (strcmp(name, project_name) == 0) return true;
    if (!wprefs.begin(WIFI_NS, false)) return false;
    char verified[sizeof(project_name)] = {};
    const size_t length = strlen(name);
    const bool saved = wprefs.putString(PROJECT_NAME_KEY, name) == length &&
                       wprefs.getString(PROJECT_NAME_KEY, verified, sizeof(verified)) == length + 1 &&
                       strcmp(verified, name) == 0;
    if (!saved && wprefs.putString(PROJECT_NAME_KEY, project_name) != strlen(project_name))
        LOG_MAIN("[web] 项目名存储回滚失败");
    wprefs.end();
    if (saved) copy_str(project_name, sizeof(project_name), name);
    return saved;
}

/**
 * 清除 WiFi 凭据和 mDNS 名称
 * @param factory_reset 是否同时恢复指示灯开关与网页项目名的出厂默认值
 */
static void forget_wifi_creds(const bool factory_reset = false) {
    if (wprefs.begin(WIFI_NS, false)) {
        if (factory_reset) {
            wprefs.clear();
        } else {
            for (const char *key : {"ssid", "pass", "mdns"}) {
                if (wprefs.isKey(key)) wprefs.remove(key);
            }
        }
        wprefs.end();
    }
    sta_ssid[0] = sta_pass[0] = 0;
    copy_str(mdns_name, sizeof(mdns_name), DEFAULT_MDNS_NAME);
}

// ============================================================
// WiFi 状态机
// ============================================================
/**
 * 获取当前应显示的 WiFi 灯效
 * @return 当前配网、连接、重试、已连接或关闭状态
 * 首次提交的新凭据失败时短暂显示重试双闪，之后回到配网慢闪
 */
static HalWifiLedState wifi_indicator_state() {
    if (WiFi.status() == WL_CONNECTED) return HalWifiLedState::connected;
    if (wifi_state == ST_CONNECTING) return HalWifiLedState::connecting;
    if (wifi_state == ST_RETRY_WAIT) return HalWifiLedState::retry_wait;
    if (wifi_failure_led_active) {
        if (static_cast<int32_t>(millis() - wifi_failure_led_deadline) < 0) return HalWifiLedState::retry_wait;
        wifi_failure_led_active = false;
    }
    return ap_mode ? HalWifiLedState::configuring : HalWifiLedState::off;
}

/**
 * 刷新当前 WiFi 状态灯
 * @param state 要显示的灯效，默认由 WiFi 状态机决定
 * 开关关闭时统一熄灯，具体板载灯脚和冲突检查由平台适配层处理
 */
static void wifi_indicator_run(const HalWifiLedState state = wifi_indicator_state()) {
    hal_wifi_led_run(wifi_led_enabled ? state : HalWifiLedState::off);
}

// 切换 WiFi 模式（模式确定后 WiFi 协议栈才算初始化，此时才能关省电）
/**
 * 切换 WiFi 工作模式
 * @param m WiFi 模式
 * 设置模式后关闭 WiFi 省电，保证网页和串口响应及时
 */
static void wifi_set_mode(const wifi_mode_t m) {
    WiFi.mode(m);
    WiFi.setSleep(false);
}

/**
 * 发起已保存 WiFi 的异步连接
 * 清除上次临时失败提示并快速闪灯；保留配网热点，由主循环检查连接结果与超时，不等待路由器响应
 */
static void start_sta_connect() {
    wifi_failure_led_active = false;
    wifi_set_mode(ap_mode ? WIFI_AP_STA : WIFI_STA);
    WiFi.begin(sta_ssid, sta_pass);
    wifi_state = ST_CONNECTING;
    connect_deadline = millis() + STA_TIMEOUT_MS;
    LOG_MAIN("[web] 正在连接已保存的 WiFi '%s' ...", sta_ssid);
}

/**
 * 结束失败的 STA 连接并安排下次重试
 * 保留配网热点和已保存凭据；未配置网络时保持空闲，不安排重连
 */
static void schedule_sta_retry() {
    WiFi.disconnect();
    wifi_state = sta_ssid[0] ? ST_RETRY_WAIT : ST_IDLE;
    retry_deadline = millis() + STA_RETRY_MS;
    if (sta_ssid[0])
        LOG_MAIN("[web] %u 秒后重试已保存的 WiFi '%s'", STA_RETRY_MS / 1000, sta_ssid);
}

/**
 * 启动配网热点
 * 停止离线 mDNS，创建固定网段的 AP，并把 DNS 通配请求指向自身，实现强制门户
 */
static void start_config_ap() {
    MDNS.end();
    mdns_started = false;
    mdns_active_name[0] = 0;
    wifi_set_mode(WIFI_AP_STA);
    const char *ssid = build_ap_ssid();
    // 固定 AP 网段，并把网关/DNS 都指向自己，客户端才能被强制门户接管
    WiFi.softAPConfig(
        IPAddress(192, 168, 4, 1),
        IPAddress(192, 168, 4, 1),
        IPAddress(255, 255, 255, 0)
    );
    WiFi.softAP(ssid, AP_PASS);
    dns.start(53, "*", WiFi.softAPIP());
    ap_mode = true;
    LOG_MAIN("[web] 未连接 WiFi，配网热点 '%s' 已开启：连上后访问 http://%s/", ssid, WiFi.softAPIP().toString().c_str());
}

/**
 * 处理 STA 连接成功
 * 退出连接状态、停止强制门户 DNS 和配网热点，切回 STA 并按当前配置启动 mDNS 服务
 */
static void on_sta_connected() {
    wifi_state = ST_IDLE;
    if (ap_mode) dns.stop();
    wifi_set_mode(WIFI_STA);
    ap_mode = false;
    start_mdns();
    LOG_MAIN("[web] 已连接 WiFi '%s'：http://%s/", sta_ssid, WiFi.localIP().toString().c_str());
}

// ------------------------------ wifi end ------------------------------


// ------------------------------ 霍尔 start ------------------------------

/**
 * 严格解析霍尔接口中的无符号整数
 * @param key 查询或表单参数名
 * @param value 输出的 32 位无符号整数
 * @return true 表示参数存在且完整落在 0..UINT32_MAX
 * 拒绝负数、空串、尾随字符和溢出，供历史游标与检测设置共用
 */
static bool parse_hall_uint(const char *key, uint32_t &value) {
    if (!server.hasArg(key)) return false;
    const String raw = server.arg(key);
    if (raw.length() == 0) return false;
    uint32_t parsed = 0;
    for (size_t i = 0; i < raw.length(); ++i) {
        const char c = raw[i];
        if (c < '0' || c > '9') return false;
        const auto digit = static_cast<uint32_t>(c - '0');
        if (parsed > (UINT32_MAX - digit) / 10u) return false;
        parsed = parsed * 10u + digit;
    }
    value = parsed;
    return true;
}

/**
 * 写入有效读数或空值
 * @param out 目标 JSON 对象
 * @param key 字段名
 * @param valid 是否存在有效数据
 * @param value ADC 读数或统计值
 * 无效值使用 null，不能把缺失样本画成零点
 */
static void set_hall_value(JsonObject out, const char *key, const bool valid, const uint16_t value) {
    if (valid) out[key] = value;
    else out[key] = nullptr;
}

/**
 * 写入霍尔检测配置字段
 * @param out 目标 JSON 对象
 * @param config 已保存的通道检测参数
 */
static void write_hall_detection(JsonObject out, const HallDetectionConfig &config) {
    out["lower"] = config.lower;
    out["upper"] = config.upper;
    out["timeout_s"] = config.timeout_s;
}

/**
 * 保存单个通道的霍尔双阈值与超时设置
 * 校验通道和打开弹框时的引脚，写入并回读成功后才应用；失败时保留原运行配置
 * 主循环在下一次检测时重新计时，HTTP 回调不执行检测或电机动作
 */
static void handle_hall_detection_save() {
    uint32_t channel = 0, pin = 0, lower = 0, upper = 0, timeout = 0;
    if (server.args() != 5 || !parse_hall_uint("channel", channel) || channel >= static_cast<uint32_t>(active_channel_count()) ||
        channel >= IO_CONFIG_MAX_CHANNELS || !parse_hall_uint("pin", pin) ||
        !parse_hall_uint("lower", lower) || !parse_hall_uint("upper", upper) ||
        !parse_hall_uint("timeout_s", timeout) || lower >= upper || upper > 4095u ||
        timeout > MAX_HALL_TIMEOUT_S) {
        server.send(400, "application/json",
                    "{\"ok\":false,\"msg\":\"请提供有效通道、引脚及整数参数：0 ≤ 下限 < 上限 ≤ 4095，超时 0～36 秒\"}");
        return;
    }
    if (pin != static_cast<uint32_t>(IO_CONFIG.hall[channel]) ||
        !io_config_hall_pin_available(IO_CONFIG.hall[channel])) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"霍尔接线已变更或未配置，请刷新页面后重试\"}");
        return;
    }
    const HallDetectionConfig config = {static_cast<uint16_t>(lower), static_cast<uint16_t>(upper), timeout};
    const auto &previous = HALL_DETECTION[channel];
    if (previous.lower != config.lower || previous.upper != config.upper || previous.timeout_s != config.timeout_s) {
        SettingsData candidate = settings_snapshot();
        candidate.hall_detection[channel] = config;
        if (!settings_write_validated_snapshot(candidate)) {
            server.send(500, "application/json", "{\"ok\":false,\"msg\":\"保存或回读校验失败，原检测设置仍生效，请重新保存\"}");
            return;
        }
        HALL_DETECTION[channel] = config;
        LOG_MAIN("[hall] 通道 %u 检测设置已保存：下限=%u，上限=%u，超时=%lu 秒（0=关闭）",
                 static_cast<unsigned>(channel + 1), static_cast<unsigned>(config.lower), static_cast<unsigned>(config.upper),
                 static_cast<unsigned long>(config.timeout_s));
    }
    JsonDocument doc;
    doc["ok"] = true;
    doc["channel"] = channel;
    doc["pin"] = pin;
    write_hall_detection(doc["detection"].to<JsonObject>(), config);
    String j;
    Json::write(doc, j);
    server.send(200, "application/json", j);
}

/**
 * 向 JSON 对象写入霍尔读数、统计、检测状态和增量历史快照
 * @param out 接收霍尔字段的 JSON 对象
 * @param has_cursor 是否提供历史游标
 * @param requested_epoch 浏览器上次收到的历史纪元
 * @param requested_cursor 浏览器上次收到的历史游标
 * @param epoch 返回快照的纪元
 * @param delivered 返回本次最后一个历史游标
 * @param more 返回是否仍有历史待补齐
 * 每次最多返回 50 个时间桶，more 提示继续读取；纪元变化或游标失效时从现存最早数据重新分页
 * 只读取主循环缓存，不在 HTTP 回调中采样；传输年龄相对 now_ms，毫秒和游标回绕均按无符号差值处理
 */
static void hall_json(const JsonObject out, const bool has_cursor, const uint32_t requested_epoch,
                      const uint32_t requested_cursor, uint32_t &epoch, uint32_t &delivered, bool &more) {
    const HallHistoryInfo info = hall_sensor_history_info();
    const HallDetectionStatus detection = hall_sensor_detection_status();
    const HallDetectionEvent event = hall_sensor_last_event();
    const auto current = BambuBus_current_channel_status();
    const uint32_t distance = info.cursor - requested_cursor;
    const bool reset = !has_cursor || requested_epoch != info.epoch || distance > info.count;
    const uint32_t remaining = reset ? info.count : distance;
    const uint32_t count = remaining > 50u ? 50u : remaining;
    const uint32_t first = reset ? info.cursor - info.count + 1u : requested_cursor + 1u;
    epoch = info.epoch;
    delivered = count ? first + count - 1u : info.cursor;
    more = remaining > count;
    out["epoch"] = info.epoch;
    out["cursor"] = delivered;
    out["reset"] = reset;
    out["more"] = more;
    out["interval_ms"] = HALL_HISTORY_INTERVAL_MS;
    out["now_ms"] = info.now_ms;
    const JsonObject ev = out["event"].to<JsonObject>();
    ev["sequence"] = event.sequence;
    ev["channel"] = event.channel;
    ev["type"] = event.type;
    const JsonArray list = out["channels"].to<JsonArray>();
    for (int channel = 0; channel < info.channels; ++channel) {
        const HallChannelStatus status = hall_sensor_status(channel);
        JsonObject item = list.add<JsonObject>();
        item["channel"] = channel;
        item["pin"] = status.pin;
        set_hall_value(item, "raw", status.valid, status.raw);
        set_hall_value(item, "min", status.statistics_valid, status.minimum);
        set_hall_value(item, "max", status.statistics_valid, status.maximum);
        set_hall_value(item, "avg", status.statistics_valid, status.average);
        set_hall_value(item, "avg_1s", status.average_1s != HALL_INVALID_VALUE, status.average_1s);
        set_hall_value(item, "avg_5s", status.average_5s != HALL_INVALID_VALUE, status.average_5s);
        auto det = item["detection"].to<JsonObject>();
        write_hall_detection(det, HALL_DETECTION[channel]);
        const bool monitored = detection.channel == channel;
        const char *state = monitored ? detection.state :
            current.channel == channel && strcmp(current.state, "pending") == 0 ? "pending" : "inactive";
        det["state"] = state;
        det["idle_ms"] = monitored ? detection.idle_ms : 0u;
        auto points = item["points"].to<JsonArray>();
        if (status.configured) {
            for (uint32_t offset = 0; offset < count; ++offset) {
                const uint32_t cursor = first + offset;
                HallHistoryPoint point = {};
                const bool valid = hall_sensor_history_point(channel, cursor, point) &&
                                   point.average != HALL_INVALID_VALUE;
                const uint32_t age = info.now_ms - info.end_ms +
                                     (info.cursor - cursor) * HALL_HISTORY_INTERVAL_MS;
                JsonArray entry = points.add<JsonArray>();
                entry.add(age);
                if (valid) { entry.add(point.average); entry.add(point.minimum); entry.add(point.maximum); }
                else { entry.add(nullptr); entry.add(nullptr); entry.add(nullptr); }
            }
        }
    }
}

/**
 * 处理 HTTP 霍尔查询
 * 严格校验成对的纪元与游标参数，按最多 50 个时间桶返回缓存快照
 */
static void handle_hall() {
    const bool has_cursor = server.hasArg("cursor");
    uint32_t cursor = 0, epoch = 0;
    if (has_cursor != server.hasArg("epoch") ||
        (has_cursor && (!parse_hall_uint("cursor", cursor) || !parse_hall_uint("epoch", epoch)))) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"霍尔游标与纪元须同时提供有效的无符号整数\"}");
        return;
    }
    uint32_t delivered = 0, response_epoch = 0;
    bool more = false;
    JsonDocument doc;
    hall_json(doc.to<JsonObject>(), has_cursor, epoch, cursor, response_epoch, delivered, more);
    String json;
    const bool ok = Json::write(doc, json);
    server.sendHeader("Cache-Control", "no-store");
    server.send(ok ? 200 : 503, "application/json",
                ok ? json : "{\"ok\":false,\"msg\":\"可用内存不足，请稍后重试\"}");
}

// ------------------------------ 霍尔 end ------------------------------

/**
 * 写入传感器读数字段，无效时写入 null
 * @param out 目标 JSON 对象
 * @param key 字段名
 * @param valid 读数是否有效
 * @param value 读数值
 * 网页据此区分“未检测到/读取失败”和真实的 0 值
 */
static void add_sensor_json(JsonObject out, const char *key, const bool valid, const float value) {
    if (valid) out[key] = Json::round(value, 2);
    else out[key] = nullptr;
}

/**
 * 向状态或配网响应写入 STA 的首选 IPv6 地址，未取得的地址返回空串
 * @param out 目标 JSON 对象
 * @param connected 是否已连接目标 WiFi，热点状态和断线期间不返回旧地址
 * 优先显示全局地址，其次为唯一本地地址（ULA），链路本地地址单独提供且不带设备端网卡编号
 */
static void append_sta_ipv6(JsonObject out, const bool connected) {
#if CONFIG_LWIP_IPV6
    char ipv6[INET6_ADDRSTRLEN] = {};
    char link_local[INET6_ADDRSTRLEN] = {};
    if (connected && WiFi.STA.netif()) {
        esp_ip6_addr_t addresses[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
        const int count = esp_netif_get_all_preferred_ip6(WiFi.STA.netif(), addresses);
        for (int i = 0; i < count; ++i) {
            const auto type = esp_netif_ip6_get_addr_type(&addresses[i]);
            if (type == ESP_IP6_ADDR_IS_LINK_LOCAL)
                inet_ntop(AF_INET6, addresses[i].addr, link_local, sizeof(link_local));
            else if (type == ESP_IP6_ADDR_IS_GLOBAL || (type == ESP_IP6_ADDR_IS_UNIQUE_LOCAL && !ipv6[0]))
                inet_ntop(AF_INET6, addresses[i].addr, ipv6, sizeof(ipv6));
        }
    }
    out["ipv6"] = ipv6;
    out["ipv6_link_local"] = link_local;
#else
    out["ipv6"] = "";
    out["ipv6_link_local"] = "";
#endif
}

/**
 * 向 JSON 对象写入运行状态快照，供 HTTP 与 WebSocket 共用
 * @param out 接收状态字段的 JSON 对象
 * 汇总 WiFi、项目、总线、局域网换料、HA 阶段、有效当前通道、电机、耗材和传感器；五通压下状态、时长及暂停进度只读取主循环缓存
 * wifi_connected 表示设备实际的 WiFi STA 连接状态，ip 保持 IPv4，ipv6 和 ipv6_link_local 随地址分配更新
 * mdns 保留配置名称，mdns_active 返回重名避让后的实际名称，离线或尚未读取时为空
 * bus 返回当前生效的 RX/TX/DE 引脚和 485 模块测试状态
 * filament_meters 按启用的全局通道顺序返回累计耗材长度，单位为米
 * filament_colors 按启用的全局通道顺序返回记录中的 #RRGGBB，供网页以不透明圆点显示
 * filament_alpha 按相同顺序返回 0-255 的 A 分量，0 为完全透明，255 为不透明
 * buffer_switch 按通道返回缓冲微动状态：-2 未配置，-1 输入不可用或等待采样，0 恢复，1 触发
 * buffer_timeout 按通道返回缓冲补料超时标记：1 已超时停车等待电平恢复，0 正常
 * motors[i].feed_ignored 仅在有线打印机仍向当前通道重复请求已手动停止的进料时返回 true
 * 未配置的 HA、局域网和 I2C 只保留启用标记，无提示的空闲电机只输出空对象，减少每秒推送体积
 */
static void status_json(JsonObject out) {
    const bool wifi_connected = WiFi.status() == WL_CONNECTED;
    const IPAddress ip = ap_mode ? WiFi.softAPIP() : WiFi.localIP();
    out["mode"] = ap_mode ? "AP" : "STA";
    out["wifi_connected"] = wifi_connected;
    out["ip"] = ip.toString();
    append_sta_ipv6(out, wifi_connected && !ap_mode);
    out["ssid"] = ap_mode ? "" : sta_ssid;
    out["mdns"] = mdns_name;
    out["mdns_active"] = mdns_active_name;
    out["wifi_led_enabled"] = wifi_led_enabled;
    out["rssi"] = ap_mode ? 0 : WiFi.RSSI();
    out["mac"] = WiFi.macAddress();
    out["uptime"] = millis() / 1000;
    // 一次读取即可得到空闲量和总堆大小
    multi_heap_info_t heap_info{};
    heap_caps_get_info(&heap_info, MALLOC_CAP_INTERNAL);
    out["heap"] = static_cast<uint32_t>(heap_info.total_free_bytes);
    out["heap_total"] = static_cast<uint32_t>(heap_info.total_free_bytes + heap_info.total_allocated_bytes);
    out["chip"] = ESP.getChipModel();
    out["project"] = project_preset_match(settings_snapshot());
    out["rs485"] = RS485_MODE;
    const auto [test_state, test_sent, test_total] = BambuBus_rs485_test_status();
    auto bus = out["bus"].to<JsonObject>();
    bus["rx"] = BUS_RX;
    bus["tx"] = BUS_TX;
    bus["de"] = BUS_DE;
    bus["paused"] = BambuBus_manual_paused();
    auto test = bus["test"].to<JsonObject>();
    test["state"] = test_state;
    test["sent"] = test_sent;
    test["total"] = test_total;
    out["buslog"] = BUS_LOG_ENABLE;
    out["channels"] = BMCU_motor_count();
    auto cm = out["cm"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++) cm.add(CHANNEL_MODE[i]);
    out["printer"] = BambuBus_printer_status();
    home_assistant_append_status(out);
    const LanAmsStatus lan = lan_ams_status();
    const bool lan_enabled = lan_ams_enabled();
    auto lan_out = out["lan_ams"].to<JsonObject>();
    lan_out["enabled"] = lan_enabled;
    if (lan_enabled) {
        lan_out["connected"] = lan.connected;
        lan_out["paired"] = lan.paired;
        lan_out["busy"] = lan.busy;
        lan_out["current_channel"] = lan.current_channel;
        lan_out["target_channel"] = lan.target_channel;
        lan_out["age_ms"] = lan.age_ms == UINT32_MAX ? -1 : static_cast<int32_t>(lan.age_ms);
        lan_out["state"] = lan.state;
        lan_out["error"] = lan.error;
    }
    const auto [channel, state] = BambuBus_current_channel_status();
    out["current_channel"] = channel;
    out["current_channel_state"] = state;
    out["motor_limit"] = BMCU_motor_limit();
    out["motor_running"] = BMCU_running_count();
    const auto [elapsed_s, timeout_s] = BMCU_total_switch_pause_status();
    auto total_switch = out["total_switch"].to<JsonObject>();
    total_switch["pin"] = IO_CONFIG.switch_pin;
    total_switch["active_level"] = TOTAL_SWITCH_ACTIVE_LEVEL;
    total_switch["pressed"] = BMCU_total_switch_state();
    total_switch["pressed_elapsed_s"] = BMCU_total_switch_pressed_elapsed_s();
    total_switch["pause_elapsed_s"] = elapsed_s;
    total_switch["pause_timeout_s"] = timeout_s;
    auto motors = out["motors"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++) {
        const auto [direction, source, remaining_ms, queue_position, queued_direction, queued_source, feed_ignored] = BMCU_motor_status(i);
        auto motor = motors.add<JsonObject>();
        if (feed_ignored && i == channel && !lan_enabled && strcmp(state, "feeding") == 0)
            motor["feed_ignored"] = true;
        if (direction) {
            motor["dir"] = direction;
            motor["source"] = static_cast<int>(source);
            motor["remaining_ms"] = remaining_ms;
        }
        if (queue_position) {
            motor["queue_position"] = queue_position;
            motor["queued_dir"] = queued_direction;
            motor["queued_source"] = static_cast<int>(queued_source);
        }
    }
    // 每个通道的微动开关状态：1=有料 0=无料 -1=该通道没有微动开关
    auto fl = out["fl"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++) fl.add(BMCU_channel_filament_state(i));
    auto filament_meters = out["filament_meters"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++) filament_meters.add(get_filament_meters(i));
    auto buffer_switch = out["buffer_switch"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++)
        buffer_switch.add(IO_CONFIG.buffer_switch[i] == PIN_NONE ? -2 : BMCU_buffer_switch_state(i));
    auto buffer_timeout = out["buffer_timeout"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++) buffer_timeout.add(BMCU_buffer_switch_timeout(i));
    auto filament_colors = out["filament_colors"].to<JsonArray>();
    for (int i = 0; i < active_channel_count(); i++) {
        char color[8];
        snprintf(color, sizeof(color), "#%02X%02X%02X",
                 get_filament_color_R(i), get_filament_color_G(i), get_filament_color_B(i));
        filament_colors.add(color);
    }
    auto filament_alpha = out["filament_alpha"].to<JsonArray>();
    for (int i = 0; i < active_channel_count(); i++) filament_alpha.add(get_filament_color_A(i));
    out["maintenance"] = BMCU_can_maintain();
    out["cli"] = WiFi.softAPgetStationNum();
    out["version"] = FW_VERSION;
    out["target"] = FW_TARGET;
    out["build"] = FW_BUILD;
    out["otaurl"] = OTA_URL;
    out["otanotify"] = OTA_NOTIFY;
    const bool i2c_configured = i2c_bus_configured();
    const auto &[aht20_online, aht20_valid, bmp280_online, bmp280_valid, temperature_c, humidity_pct, bmp_temperature_c, pressure_hpa] = env_sensor_status();
    auto i2c = out["i2c"].to<JsonObject>();
    i2c["configured"] = i2c_configured;
    if (i2c_configured) {
        i2c["pcf"] = PCF8575_is_online();
        auto pcf_devices = i2c["pcf_devices"].to<JsonArray>();
        for (uint8_t device = 0; device < PCF8575_DEVICE_COUNT; ++device) {
            auto entry = pcf_devices.add<JsonObject>();
            entry["address"] = PCF8575_ADDR + device;
            entry["online"] = PCF8575_is_online(device);
        }
        i2c["aht20"] = aht20_online;
        i2c["bmp280"] = bmp280_online;
    }
    auto env = out["env"].to<JsonObject>();
    add_sensor_json(env, "aht_temp", aht20_online && aht20_valid, temperature_c);
    add_sensor_json(env, "humidity", aht20_online && aht20_valid, humidity_pct);
    add_sensor_json(env, "bmp_temp", bmp280_online && bmp280_valid, bmp_temperature_c);
    add_sensor_json(env, "pressure", bmp280_online && bmp280_valid, pressure_hpa);
}

// ------------------------------ WebSocket start ------------------------------


// WebSocket 任务只处理网络和订阅消息，业务快照仍由主循环生成
static constexpr uint8_t WS_CLIENTS = 4;
static httpd_handle_t ws_server = nullptr;
static char ws_token[33] = {};
static QueueHandle_t ws_events = nullptr;
static portMUX_TYPE ws_lock = portMUX_INITIALIZER_UNLOCKED;
static bool ws_worker_busy = false;
namespace {
    struct WsSession {
        int fd = -1;
        uint32_t generation = 0;
        bool closing = false;
        bool authenticated = false;
    };
    enum class WsEventType : uint8_t { Status, Hall, Ack };
    struct WsEvent {
        WsEventType type;
        uint8_t slot;
        uint32_t generation, id, epoch, cursor;
        bool has_cursor;
    };
    struct WsClient {
        uint32_t generation = 0, seen_ms = 0;
        uint32_t status_id = 0, status_started = 0, status_due = 0;
        uint32_t hall_id = 0, epoch = 0, cursor = 0, hall_due = 0;
        uint32_t pending_seq = 0, pending_id = 0, pending_since = 0;
        uint32_t pending_epoch = 0, pending_cursor = 0;
        bool has_cursor = false, pending_hall = false;
    };
    struct WsSend {
        uint8_t slot{};
        WsSession session;
        String payload;       // 独立正文，shared 为 true 时忽略
        bool shared = false;  // true 表示发送主循环复用的 ws_tx
    };
}
static WsSession ws_sessions[WS_CLIENTS];
static WsClient ws_clients[WS_CLIENTS];
static String ws_tx;          // 主循环写入、网络任务发送的共享正文，复用容量避免每秒重新分配

/**
 * 复制网络任务维护的连接身份
 * @param slot 固定客户端槽号
 * @return 包含描述符和连接代次的快照
 */
static WsSession ws_session_snapshot(const uint8_t slot) {
    portENTER_CRITICAL(&ws_lock);
    const WsSession session = ws_sessions[slot];
    portEXIT_CRITICAL(&ws_lock);
    return session;
}

/**
 * 释放断开的固定会话槽
 * @param context HTTPD 保存的会话槽指针
 * 由网络任务调用，不依赖事件队列容量，也不释放静态内存
 */
static void ws_session_free(void *context) {
    auto *session = static_cast<WsSession *>(context);
    portENTER_CRITICAL(&ws_lock);
    session->fd = -1;
    portEXIT_CRITICAL(&ws_lock);
}

/**
 * 在网络任务中补齐短写并限制单次发送时间
 * @param handle HTTPD 服务句柄
 * @param fd 当前连接描述符
 * @param data 待发送数据
 * @param length 数据长度
 * @param flags socket 发送标志
 * @return 完整发送的字节数；超时或失败返回负值，调用方关闭连接
 */
static int ws_socket_send(const httpd_handle_t handle,const int fd, const char *data,const size_t length,const int flags) {
    (void)handle;
    size_t sent = 0;
    const uint32_t started = millis();
    while (sent < length) {
        const int count = send(fd, data + sent, length - sent, flags);
        if (count <= 0) return HTTPD_SOCK_ERR_FAIL;
        sent += static_cast<size_t>(count);
        if (sent < length && millis() - started >= 100u) return HTTPD_SOCK_ERR_TIMEOUT;
    }
    return static_cast<int>(sent);
}

/**
 * 读取 WebSocket 控制消息中的无符号整数
 * @param json 控制消息对象
 * @param name 字段名称
 * @param value 返回完整的 32 位整数
 * @return 字段为 0..UINT32_MAX 整数时返回 true
 */
static bool ws_read_uint(const JsonVariantConst json, const char *name, uint32_t &value) {
    return Json::uint(json, name, value);
}

/**
 * 返回本次启动的 WebSocket 验证凭据
 * 浏览器通过现有 HTTP 同源及 localhost CORS 规则读取，服务未启动时返回 503
 */
static void handle_ws_token() {
    server.sendHeader("Cache-Control", "no-store");
    if (!ws_server) {
        server.send(503, "application/json", "{\"ok\":false,\"msg\":\"WebSocket 尚未启动\"}");
        return;
    }
    JsonDocument doc;
    doc["token"] = ws_token;
    String body;
    Json::write(doc, body);
    server.send(200, "application/json", body);
}

/**
 * 在 TCP 连接建立时初始化 WebSocket 会话
 * @param handle HTTPD 服务句柄
 * @param fd 新连接描述符
 * @return 会话和发送回调准备成功时返回 ESP_OK，否则关闭新连接
 * 不依赖新版 SDK 已移除的 GET 握手回调，未验证的连接不能订阅状态
 */
static esp_err_t ws_session_open(const httpd_handle_t handle,const  int fd) {
    static uint32_t generation = 0;
    for (auto & ws_session : ws_sessions) {
        if (ws_session.fd >= 0) continue;
        if (++generation == 0) ++generation;
        constexpr timeval timeout = {.tv_sec = 0, .tv_usec = 100000};
        if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0 ||
            httpd_sess_set_send_override(handle, fd, ws_socket_send) != ESP_OK) return ESP_FAIL;
        portENTER_CRITICAL(&ws_lock);
        ws_session = {fd, generation, false, false};
        portEXIT_CRITICAL(&ws_lock);
        httpd_sess_set_ctx(handle, fd, &ws_session, ws_session_free);
        return ESP_OK;
    }
    return ESP_FAIL;
}

/**
 * 接收 WebSocket 验证、订阅和逐帧确认
 * @param request 当前 HTTPD 请求
 * @return 成功入队返回 ESP_OK；非法消息或队列已满时关闭连接
 * 接收上限为 192 字节，回调不读取业务快照、不执行电机动作
 */
static esp_err_t handle_ws(httpd_req_t *request) {
    if (request->method == HTTP_GET) return ESP_OK;
    auto *session = static_cast<WsSession *>(request->sess_ctx);
    if (!session || session->closing) return ESP_FAIL;
    httpd_ws_frame_t frame = {};
    if (httpd_ws_recv_frame(request, &frame, 0) != ESP_OK ||
        frame.type != HTTPD_WS_TYPE_TEXT || !frame.final || frame.len == 0 || frame.len > 192) return ESP_FAIL;
    char payload[193] = {};
    frame.payload = reinterpret_cast<uint8_t *>(payload);
    if (httpd_ws_recv_frame(request, &frame, sizeof(payload) - 1) != ESP_OK) return ESP_FAIL;
    JsonDocument json;
    String type;
    bool valid = Json::parse(json, payload, frame.len) && Json::string(json, "type", type);
    if (!session->authenticated) {
        String token;
        valid = valid && type == "hello" && Json::string(json, "token", token) && token == ws_token;
        if (!valid) return ESP_FAIL;
        portENTER_CRITICAL(&ws_lock);
        session->authenticated = true;
        portEXIT_CRITICAL(&ws_lock);
        return ESP_OK;
    }
    WsEvent event = {};
    event.slot = static_cast<uint8_t>(session - ws_sessions);
    event.generation = session->generation;
    if (valid && type == "ack") {
        event.type = WsEventType::Ack;
        valid = ws_read_uint(json, "seq", event.id) && event.id != 0;
    } else if (valid && type == "status") {
        event.type = WsEventType::Status;
        valid = ws_read_uint(json, "id", event.id) && event.id != 0;
    } else if (valid && type == "hall") {
        event.type = WsEventType::Hall;
        event.has_cursor = Json::has(json, "cursor");
        valid = ws_read_uint(json, "id", event.id) &&
                event.has_cursor == Json::has(json, "epoch") &&
                (!event.has_cursor || (ws_read_uint(json, "epoch", event.epoch) && ws_read_uint(json, "cursor", event.cursor)));
    } else valid = false;
    return valid && xQueueSend(ws_events, &event, 0) == pdTRUE ? ESP_OK : ESP_FAIL;
}

/**
 * 在 HTTPD 任务中发送快照或关闭指定代次的连接
 * @param argument 发送工作；正文来自共享 ws_tx 或独立 payload
 * 发送前核对会话身份，描述符复用时丢弃旧工作；空正文表示关闭
 */
static void ws_send_work(void *argument) {
    auto *work = static_cast<WsSend *>(argument);
    auto &session = ws_sessions[work->slot];
    if (session.fd == work->session.fd && session.generation == work->session.generation &&
        !session.closing && httpd_sess_get_ctx(ws_server, session.fd) == &session) {
        const String &body = work->shared ? ws_tx : work->payload;
        httpd_ws_frame_t frame = {};
        frame.type = HTTPD_WS_TYPE_TEXT;
        frame.payload = reinterpret_cast<uint8_t *>(const_cast<char *>(body.c_str()));
        frame.len = body.length();
        if (frame.len == 0 || httpd_ws_send_frame_async(ws_server, session.fd, &frame) != ESP_OK) {
            portENTER_CRITICAL(&ws_lock);
            session.closing = true;
            portEXIT_CRITICAL(&ws_lock);
            shutdown(session.fd, SHUT_RDWR);
        }
    }
    delete work;
    portENTER_CRITICAL(&ws_lock);
    ws_worker_busy = false;
    portEXIT_CRITICAL(&ws_lock);
}

/**
 * 向网络任务转交待发送正文
 * @param slot 客户端槽号
 * @param payload 独立正文，发送后转移所有权；为空指针时发送共享 ws_tx
 * @return 成功入队返回 true，失败后由主循环重试
 * 正文为空表示关闭连接
 */
static bool ws_queue_send(const uint8_t slot, String *payload = nullptr) {
    const WsSession session = ws_session_snapshot(slot);
    if (session.fd < 0 || session.closing || session.generation != ws_clients[slot].generation) return false;
    auto *work = new (std::nothrow) WsSend;
    if (!work) return false;
    work->slot = slot;
    work->session = session;
    work->shared = payload == nullptr;
    if (payload) work->payload = std::move(*payload);
    portENTER_CRITICAL(&ws_lock);
    ws_worker_busy = true;
    portEXIT_CRITICAL(&ws_lock);
    if (httpd_queue_work(ws_server, ws_send_work, work) == ESP_OK) return true;
    delete work;
    portENTER_CRITICAL(&ws_lock);
    ws_worker_busy = false;
    portEXIT_CRITICAL(&ws_lock);
    return false;
}

/**
 * 使主循环订阅状态与网络连接代次保持一致
 * @param slot 客户端槽号
 * @param now 本轮主循环的毫秒时间
 * @return 当前槽仍连接且未开始关闭时返回 true
 */
static bool ws_sync_client(const uint8_t slot,const uint32_t now) {
    const WsSession session = ws_session_snapshot(slot);
    auto &client = ws_clients[slot];
    if (session.fd < 0 || session.closing) {
        client = {};
        return false;
    }
    if (client.generation != session.generation) {
        client = {};
        client.generation = session.generation;
        client.seen_ms = now;
    }
    return true;
}

/**
 * 在主循环中处理订阅并生成有界的实时快照
 * 每轮最多读取 16 个控制事件、安排一个发送；每客户端最多一帧等待确认
 * 状态每秒现写并复用 ws_tx，霍尔每页最多 50 桶，确认后才推进历史游标
 */
static void websocket_run() {
    if (!ws_server) return;
    const uint32_t now = millis();
    WsEvent event{};
    for (uint8_t received = 0; received < 16 && xQueueReceive(ws_events, &event, 0) == pdTRUE; ++received) {
        if (!ws_sync_client(event.slot, now)) continue;
        auto &client = ws_clients[event.slot];
        if (client.generation != event.generation) continue;
        client.seen_ms = now;
        if (event.type == WsEventType::Status) {
            client.status_id = event.id;
            client.status_started = now;
            client.status_due = now;
        } else if (event.type == WsEventType::Hall) {
            client.hall_id = event.id;
            client.has_cursor = event.has_cursor;
            client.epoch = event.epoch;
            client.cursor = event.cursor;
            client.hall_due = now;
        } else if (client.pending_seq == event.id) {
            if (client.pending_hall && client.hall_id == client.pending_id) {
                client.has_cursor = true;
                client.epoch = client.pending_epoch;
                client.cursor = client.pending_cursor;
            }
            client.pending_seq = 0;
        }
    }
    portENTER_CRITICAL(&ws_lock);
    const bool busy = ws_worker_busy;
    portEXIT_CRITICAL(&ws_lock);
    if (busy) return;
    static uint8_t next_slot = 0;
    static uint32_t sequence = 0;
    for (uint8_t checked = 0; checked < WS_CLIENTS; ++checked) {
        const uint8_t slot = next_slot;
        next_slot = (next_slot + 1) % WS_CLIENTS;
        if (!ws_sync_client(slot, now)) continue;
        auto &client = ws_clients[slot];
        if ((client.pending_seq && now - client.pending_since >= 5000u) || now - client.seen_ms >= 10000u) {
            ws_tx.clear();
            ws_queue_send(slot);
            return;
        }
        if (client.pending_seq) continue;
        const bool hall = client.hall_id && static_cast<int32_t>(now - client.hall_due) >= 0;
        const bool status = client.status_id && static_cast<int32_t>(now - client.status_due) >= 0 &&
                            (!hall || static_cast<int32_t>(client.status_due - client.hall_due) <= 0);
        if (!status && !hall) continue;
        if (++sequence == 0) ++sequence;
        const uint32_t id = status ? client.status_id : client.hall_id;
        uint32_t epoch = 0, cursor = 0;
        bool more = false;
        if (status) {
            JsonDocument doc;
            doc["type"] = "status";
            doc["id"] = id;
            doc["seq"] = sequence;
            doc["elapsed_ms"] = now - client.status_started;
            status_json(doc["data"].to<JsonObject>());
            if (!Json::write(doc, ws_tx)) {
                ws_tx.clear();
                ws_queue_send(slot);
                return;
            }
            if (!ws_queue_send(slot)) return;
        } else {
            String payload;
            JsonDocument doc;
            doc["type"] = "hall";
            doc["id"] = id;
            doc["seq"] = sequence;
            hall_json(doc["data"].to<JsonObject>(), client.has_cursor, client.epoch, client.cursor, epoch, cursor, more);
            if (!Json::write(doc, payload)) {
                payload.clear();
                ws_queue_send(slot, &payload);
                return;
            }
            if (!ws_queue_send(slot, &payload)) return;
        }
        client.pending_seq = sequence;
        client.pending_id = id;
        client.pending_since = now;
        client.pending_hall = !status;
        client.pending_epoch = epoch;
        client.pending_cursor = cursor;
        if (status) client.status_due = now + 1000u;
        else client.hall_due = now + (more ? 50u : 1000u);
        return;
    }
}

/**
 * 启动独立端口上的 WebSocket 服务
 * 使用 SDK 自带 HTTPD 任务，连接、接收及发送资源有界，启动失败仍保留 HTTP 管理
 */
static void websocket_init() {
    uint8_t token_bytes[16];
    esp_fill_random(token_bytes, sizeof(token_bytes));
    for (size_t i = 0; i < sizeof(token_bytes); ++i)
        snprintf(ws_token + i * 2, 3, "%02x", static_cast<unsigned>(token_bytes[i]));
    ws_events = xQueueCreate(16, sizeof(WsEvent));
    if (!ws_events) return;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 81;
    config.max_open_sockets = WS_CLIENTS;
    config.max_uri_handlers = 1;
    config.recv_wait_timeout = 1;
    config.send_wait_timeout = 1;
    config.open_fn = ws_session_open;
    httpd_uri_t route = {};
    route.uri = "/api/ws";
    route.method = HTTP_GET;
    route.handler = handle_ws;
    route.is_websocket = true;
    if (httpd_start(&ws_server, &config) == ESP_OK && httpd_register_uri_handler(ws_server, &route) == ESP_OK) {
        LOG_MAIN("[web] WebSocket 服务已启动，端口 81");
        return;
    }
    if (ws_server) httpd_stop(ws_server);
    ws_server = nullptr;
    vQueueDelete(ws_events);
    ws_events = nullptr;
    LOG_MAIN("[web] WebSocket 启动失败，请使用 HTTP 轮询");
}


// ------------------------------ WebSocket end ------------------------------

// ------------------------------ http start ------------------------------
#define LOG_PULL_MAX    16384      // 单次拉取日志的最大字节数

/**
 * 读取当前平台的项目列表与整套接线预览
 * 根据候选接线校验兼容性，预览包含进退料、微动和霍尔，不受当前项目的引脚占用影响
 */
static void handle_projects_get() {
    JsonDocument doc;
    doc["current"] = project_preset_match(settings_snapshot());
    const auto projects = doc["projects"].to<JsonArray>();
    for (const auto &preset : PROJECT_PRESETS) {
        if (strcmp(preset.target, hal_project_target()) != 0) continue;
        String error;
        const bool available = project_preset_validate(preset, &error);
        auto item = projects.add<JsonObject>();
        item["id"] = preset.id;
        item["name"] = preset.name;
        item["available"] = available;
        item["reason"] = error;
        item["ams"] = preset.ams;
        item["rs485"] = preset.bus.mode;
        item["rx"] = preset.bus.rx;
        item["tx"] = preset.bus.tx;
        item["de"] = preset.bus.de;
        item["sda"] = preset.bus.sda;
        item["scl"] = preset.bus.scl;
        item["switch_pin"] = preset.switch_pin;
        IoConfig io{};
        project_preset_io(preset, io);
        const int channels = preset.ams >= 1 && preset.ams <= IO_CONFIG_MAX_CHANNELS / 4 ? preset.ams * 4 : 0;
        JsonArray pins = item["pins"].to<JsonArray>();
        for (int ch = 0; ch < channels; ++ch) {
            auto row = pins.add<JsonArray>();
            row.add(io.motor[ch][0]);
            row.add(io.motor[ch][1]);
            row.add(io.microswitch[ch]);
            row.add(io.hall[ch]);
            row.add(io.buffer_switch[ch]);
        }
    }
    String j;
    Json::write(doc, j);
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", j);
}

/**
 * 保存整套项目配置并重启
 * 只接收项目 ID，兼容改名前的 ID，统一验证后保存候选快照；回调不改变当前接线或驱动电机
 */
static void handle_project_save() {
    const ProjectPreset *preset = server.hasArg("id") && server.args() == 1
        ? project_preset_find(server.arg("id").c_str()) : nullptr;
    if (!preset) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请选择有效的项目\"}");
        return;
    }
    String error;
    if (!project_preset_validate(*preset, &error)) {
        server.send(400, "application/json", Json::message(false, error.c_str()));
        return;
    }
    if (!web_config_maintenance_required()) return;
    SettingsData candidate = settings_snapshot();
    project_preset_apply(*preset, candidate);
    if (!settings_save_snapshot(candidate, &error)) {
        if (!error.isEmpty()) {
            server.send(400, "application/json", Json::message(false, error.c_str()));
            return;
        }
        server.send(500, "application/json",
                    "{\"ok\":false,\"msg\":\"保存或回读校验失败，当前接线未切换，请重试\"}");
        return;
    }
    LOG_MAIN("[web] 项目配置已保存：%s，AMS=%d，重启生效", preset->name, preset->ams);
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"项目已保存，设备正在重启\"}");
    delay(300);
    ESP.restart();
}

/**
 * 处理首页请求
 * 禁用浏览器缓存并发送构建时压缩的 HTML 管理页面，由浏览器解压
 */
static void handle_root() {
    // 页面必须和固件配套：禁掉缓存，避免升级后浏览器仍用旧页面（旧页面不认新字段）
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Content-Encoding", "gzip");
    server.send_P(200, "text/html; charset=utf-8", (PGM_P)PAGE_HTML_GZ, sizeof(PAGE_HTML_GZ));
}

/**
 * 发送构建时打包的 PWA 静态资源
 * @param asset 包含路径、类型、字节长度和压缩标记的只读资源
 * 每次使用前重新校验缓存，文本按 gzip 发送，PNG 图标保持原始字节
 */
static void handle_web_asset(const WebAsset &asset) {
    server.sendHeader("Cache-Control", "no-cache");
    if (asset.gzip) server.sendHeader("Content-Encoding", "gzip");
    server.send_P(200, asset.mime, (PGM_P)asset.data, asset.length);
}

/**
 * 处理 HTTP 运行状态查询
 * 返回主循环生成的状态快照，内存不足时提示稍后重试
 */
static void handle_status() {
    JsonDocument doc;
    status_json(doc.to<JsonObject>());
    String json;
    if (!Json::write(doc, json)) {
        server.send(503, "application/json", "{\"ok\":false,\"msg\":\"可用内存不足，请稍后重试\"}");
        return;
    }
    server.send(200, "application/json", json);
}

/**
 * 向设置 JSON 写入完整的通道引脚数组
 * @param out 目标 JSON 对象
 * @param key 字段名
 * @param pins 按通道排列的引脚，包含停用通道
 */
static void write_channel_pins(const JsonObject out, const char *key, const int32_t *pins) {
    const auto array = out[key].to<JsonArray>();
    for (int i = 0; i < IO_CONFIG_MAX_CHANNELS; ++i) array.add(pins[i]);
}

/**
 * 处理设置读取请求，单独返回主控保留脚及用途供网页展示，不改变可分配引脚列表
 * 输出动作时长、进料停止延迟及间隔、缓冲微动延迟、五通压下电平、补料方式、间隔及暂停超时、AMS 身份、通道模式、霍尔检测、局域网参数、两种电机接线、缓冲微动引脚及两类微动电平；返回已保存的访问码供设置页直接显示
 */
static void handle_settings_get() {
    JsonDocument doc;
    doc["rs485"] = RS485_MODE;
    doc["buslog"] = BUS_LOG_ENABLE;
    doc["ams"] = AMS_COUNT;
    doc["manual_ms"] = MANUAL_PULSE_MS;
    doc["auto_ms"] = AUTO_LOAD_MS;
    doc["buffer_switch_delay_ms"] = BUFFER_SWITCH_DELAY_MS;
    doc["feed_stop_delay_ms"] = FEED_STOP_DELAY_MS;
    doc["feed_stop_interval_ms"] = FEED_STOP_INTERVAL_MS;
    doc["total_switch_active_level"] = TOTAL_SWITCH_ACTIVE_LEVEL;
    doc["total_switch_feed_ms"] = TOTAL_SWITCH_FEED_MS;
    doc["total_switch_repeat"] = static_cast<int>(TOTAL_SWITCH_REPEAT);
    doc["total_switch_interval_ms"] = TOTAL_SWITCH_INTERVAL_MS;
    doc["total_switch_pause_timeout_s"] = TOTAL_SWITCH_PAUSE_TIMEOUT_S;
    doc["motor_limit"] = MOTOR_LIMIT;
    doc["effective_motor_limit"] = BMCU_motor_limit();
    doc["channels"] = BMCU_motor_count();
    doc["maxams"] = BMCU_max_ams_count();
    JsonArray ams_identity = doc["ams_identity"].to<JsonArray>();
    for (int ams = 0; ams < AMS_IDENTITY_COUNT; ++ams) {
        char serial[AMS_SERIAL_LENGTH + 1] = {};
        settings_get_ams_serial(ams, serial);
        char version[20];
        snprintf(version, sizeof(version), "%d.%d.%d.%d", AMS_VERSION[ams][0], AMS_VERSION[ams][1],
                 AMS_VERSION[ams][2], AMS_VERSION[ams][3]);
        auto item = ams_identity.add<JsonObject>();
        item["index"] = ams;
        item["serial"] = CUSTOM_SERIAL[ams];
        item["effective_serial"] = serial;
        item["ams_version"] = version;
        item["enabled"] = ams < AMS_COUNT;
    }
    JsonArray to = doc["to"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++) to.add(PULLBACK_TIMEOUT[i]);
    JsonArray cm = doc["cm"].to<JsonArray>();
    for (int i = 0; i < BMCU_motor_count(); i++) cm.add(CHANNEL_MODE[i]);
    JsonArray hall_detection = doc["hall_detection"].to<JsonArray>();
    for (int i = 0; i < active_channel_count(); ++i)
        write_hall_detection(hall_detection.add<JsonObject>(), HALL_DETECTION[i]);
    doc["otaurl"] = OTA_URL;
    doc["otanotify"] = OTA_NOTIFY;
    auto lan = doc["lan_ams"].to<JsonObject>();
    lan["printer_ip"] = LAN_AMS_CONFIG.printer_ip;
    lan["serial"] = LAN_AMS_CONFIG.serial;
    lan["access_code"] = LAN_AMS_CONFIG.access_code;
    lan["feed_ms"] = LAN_AMS_CONFIG.feed_ms;
    lan["nozzle_temp"] = LAN_AMS_CONFIG.nozzle_temp;
    auto io = doc["io"].to<JsonObject>();
    auto motor = io["motor"].to<JsonArray>();
    for (auto & i : IO_CONFIG.motor) {
        JsonArray row = motor.add<JsonArray>();
        row.add(i[0]);
        row.add(i[1]);
    }
    io["clutch_enabled"] = IO_CONFIG.clutch_enabled;
    JsonArray shared_motor = io["shared_motor"].to<JsonArray>();
    shared_motor.add(IO_CONFIG.shared_motor[0]);
    shared_motor.add(IO_CONFIG.shared_motor[1]);
    io["clutch_active_level"] = IO_CONFIG.clutch_active_level;
    io["clutch_engage_ms"] = IO_CONFIG.clutch_engage_ms;
    io["clutch_release_ms"] = IO_CONFIG.clutch_release_ms;
    io["microswitch_active_level"] = IO_CONFIG.microswitch_active_level;
    io["buffer_switch_active_level"] = IO_CONFIG.buffer_switch_active_level;
    write_channel_pins(io, "clutch", IO_CONFIG.clutch);
    write_channel_pins(io, "microswitch", IO_CONFIG.microswitch);
    write_channel_pins(io, "buffer_switch", IO_CONFIG.buffer_switch);
    write_channel_pins(io, "hall", IO_CONFIG.hall);
    String hall_pins, pins;
    io_config_append_hall_pin_options(hall_pins);
    io_config_append_pin_options(pins);
    io["hall_pins"] = serialized(hall_pins.c_str());
    io["switch_pin"] = IO_CONFIG.switch_pin;
    io["pins"] = serialized(pins.c_str());
    auto reserved = io["reserved_pins"].to<JsonObject>();
    for (int pin = 0; pin < PCF8575_VIRTUAL_PIN_BASE; ++pin) {
        const char *reason = hal_gpio_reserved_reason(pin);
        if (!reason) continue;
        char key[12];
        snprintf(key, sizeof(key), "%d", pin);
        reserved[key] = reason;
    }
    const auto &[entries, count] = fan_control_configs();
    auto fan_pins = io["fan_pins"].to<JsonArray>();
    for (size_t i = 0; i < count; ++i) fan_pins.add(entries[i].pin);
    auto pcf = doc["pcf"].to<JsonObject>();
    pcf["configured"] = i2c_bus_configured();
    pcf["sda"] = PCF_SDA;
    pcf["scl"] = PCF_SCL;
    String pcf_pins;
    io_config_append_pin_options(pcf_pins, true);
    pcf["pins"] = serialized(pcf_pins.c_str());
    auto bus = doc["bus"].to<JsonObject>();
    bus["rx"] = BUS_RX;
    bus["tx"] = BUS_TX;
    bus["de"] = BUS_DE;
    String bus_pins;
    io_config_append_pin_options(bus_pins, true);
    bus["pins"] = serialized(bus_pins.c_str());
    String j;
    Json::write(doc, j);
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", j);
}

/**
 * 严格解析范围内的十进制整数，拒绝空串和额外字节
 * @param raw 待解析的表单值
 * @param low 最小值
 * @param high 最大值
 * @param value 输出解析结果
 * @return 整数合法且在范围内时返回 true
 */
static bool parse_setting_number(const String &raw, const int low, const int high, int32_t &value) {
    if (raw.isEmpty()) return false;
    char *end;
    const long parsed = strtol(raw.c_str(), &end, 10);
    if (end != raw.c_str() + raw.length() || parsed < low || parsed > high) return false;
    value = parsed;
    return true;
}

/**
 * 校验可选整数参数，避免把不合法的文本当作零
 * @param key 参数名
 * @param low 最小值
 * @param high 最大值
 * @return 参数缺失或合法时返回 true
 */
static bool valid_number(const String &key, const int low, const int high) {
    int32_t value;
    return !server.hasArg(key) || parse_setting_number(server.arg(key), low, high, value);
}

/**
 * 解析并校验引脚参数
 * @param key 参数名
 * @param value 输出的引脚编号
 * @param allow_none 是否允许 PIN_NONE
 * @return true 表示参数存在且引脚可用
 * 把请求中的十进制引脚号解析为整数并调用 io_config_pin_available()
 */
static bool parse_io_pin(const String &key, int &value,const  bool allow_none) {
    int32_t pin;
    if (!parse_setting_number(server.arg(key), 0, 255, pin) || !io_config_pin_available(pin, allow_none)) return false;
    value = pin;
    return true;
}

/**
 * 解析候选电机接线，保留未启用模式的引脚草稿
 * @param key 参数名称
 * @param value 输出引脚编号
 * @param active 是否属于当前候选模式的生效接线
 * @return true 表示整数格式合法且生效引脚可用
 * 未启用模式只校验存储范围，切换模式时再检查 GPIO 能力和当前总线占用
 */
static bool parse_motor_io_pin(const String &key, int &value,const  bool active) {
    if (active) return parse_io_pin(key, value, true);
    int32_t pin;
    if (!parse_setting_number(server.arg(key), 0, 255, pin)) return false;
    value = pin;
    return true;
}

// I2C 总线配置：SDA/SCL 同时有效才启用，同时留空表示关闭；保存后重启生效
/**
 * 解析 I2C 引脚参数
 * @param key 请求参数名
 * @param value 输出引脚号，PIN_NONE 表示“无”
 * @return true 表示参数存在且格式合法
 * 接受 0-255 的数字或 none/255（表示未配置）
 */
static bool parse_i2c_pin(const String &key, int &value) {
    if (!server.hasArg(key)) return false;
    String raw = server.arg(key);
    raw.trim();
    if (raw.equalsIgnoreCase("none") || raw == "255") {
        value = PIN_NONE;
        return true;
    }
    char *end = nullptr;
    const long parsed = strtol(raw.c_str(), &end, 10);
    if (end == raw.c_str() || *end || parsed < 0 || parsed > 255) return false;
    value = static_cast<int>(parsed);
    return true;
}

/**
 * 处理 I2C 总线配置保存
 * 校验 SDA/SCL 必须同时配置或同时留空，清理冲突通道引脚；风扇冲突须先调整接线
 */
static void handle_pcf_save() {
    int sda = PIN_NONE;
    int scl = PIN_NONE;
    if (!parse_i2c_pin("sda", sda) || !parse_i2c_pin("scl", scl)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请选择有效的 SDA 和 SCL 引脚\"}");
        return;
    }
    if ((sda == PIN_NONE) != (scl == PIN_NONE)) {
        server.send(400, "application/json",
                    "{\"ok\":false,\"msg\":\"SDA 和 SCL 必须同时配置，或同时选择“无”关闭总线\"}");
        return;
    }
    const bool configured = sda != PIN_NONE;
    if (!web_config_maintenance_required()) return;
    SettingsData candidate = settings_snapshot();
    candidate.pcf_sda = sda;
    candidate.pcf_scl = scl;
    // 只清掉在新状态下不可用的引脚：配置时是与 SDA/SCL 冲突的，关闭时是扩展脚，
    // 其余接线保留，用户已有接线不会被整套冲掉
    const int cleared = io_config_clear_invalid_pins(candidate.io_config, configured, sda, scl);
    String error;
    if (!settings_save_snapshot(candidate, &error)) {
        const bool invalid = !error.isEmpty();
        server.send(invalid ? 400 : 500, "application/json", Json::message(false, invalid ? error.c_str() :
            "保存或回读校验失败，未切换接线，请重新保存"));
        return;
    }
    String msg = configured ? "I2C 总线已配置，设备正在重启"
                            : "I2C 总线已关闭，设备正在重启";
    if (cleared)
        msg += "；已清空 " + String(cleared) + " 个不再可用的引脚，请到「电机与微动引脚」重新配置";
    else if (configured)
        msg += "；请断电后按新引脚接线";
    if (configured)
        LOG_MAIN("[web] I2C 总线已配置：SDA=IO%d，SCL=IO%d，清空引脚数=%d，重启生效",
                 sda, scl, cleared);
    else
        LOG_MAIN("[web] I2C 总线已关闭，清空引脚数=%d，重启生效", cleared);
    server.send(200, "application/json", Json::message(true, msg.c_str()));
    delay(300);
    ESP.restart();
}

/**
 * 保存打印机接线与局域网配对配置
 * 双空 RX/TX 启用局域网；候选配置校验及写入回读成功后重启，运行期仍保留原接线和凭据
 * 未提交的凭据保持原值，显式清空时按三个字段全空校验
 */
static void handle_bus_save() {
    int rx = PIN_NONE, tx = PIN_NONE;
    if (!parse_i2c_pin("rx", rx) || !parse_i2c_pin("tx", tx) || !server.hasArg("mode") ||
        !valid_number("mode", 1, 2) || !valid_number("pair", 0, 1)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请完整填写接线，RX/TX 必须同时配置或同时为无\"}");
        return;
    }
    const bool lan = rx == PIN_NONE && tx == PIN_NONE;
    const bool pair = server.arg("pair") == "1";
    const int mode = server.arg("mode").toInt();
    if ((!lan && mode == RS485_MODE_DE && (!server.hasArg("de") || !valid_number("de", 0, 48))) ||
        (pair && !lan)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"模式 2 必须指定 DE，局域网配对需要 RX/TX 同时为无\"}");
        return;
    }
    const int de = !lan && mode == RS485_MODE_DE ? server.arg("de").toInt() : BUS_DE;
    String error;
    if (!io_config_bus_validate(rx, tx, de, mode, PCF_SDA, PCF_SCL, IO_CONFIG, active_channel_count(), &error)) {
        server.send(400, "application/json", Json::message(false, error.c_str()));
        return;
    }
    SettingsData candidate = settings_snapshot();
    candidate.bus_rx = rx; candidate.bus_tx = tx; candidate.bus_de = de; candidate.rs485_mode = mode;
    if (lan) {
        String ip = server.hasArg("lan_ip") ? server.arg("lan_ip") : candidate.lan_ams.printer_ip;
        String serial = server.hasArg("lan_serial") ? server.arg("lan_serial") : candidate.lan_ams.serial;
        String code = server.hasArg("lan_access_code") ? server.arg("lan_access_code") : candidate.lan_ams.access_code;
        ip.trim(); serial.trim(); code.trim();
        if (ip.length() >= sizeof(candidate.lan_ams.printer_ip) ||
            serial.length() >= sizeof(candidate.lan_ams.serial) || code.length() >= sizeof(candidate.lan_ams.access_code) ||
            !valid_number("lan_feed_ms", 100, MAX_PULSE_MS - 1) || !valid_number("lan_nozzle_temp", 170, 300)) {
            server.send(400, "application/json", "{\"ok\":false,\"msg\":\"局域网参数无效，进料时间为 100～29999 毫秒，温度为 170～300 ℃\"}");
            return;
        }
        copy_str(candidate.lan_ams.printer_ip, sizeof(candidate.lan_ams.printer_ip), ip.c_str());
        copy_str(candidate.lan_ams.serial, sizeof(candidate.lan_ams.serial), serial.c_str());
        copy_str(candidate.lan_ams.access_code, sizeof(candidate.lan_ams.access_code), code.c_str());
        if (server.hasArg("lan_feed_ms")) candidate.lan_ams.feed_ms = server.arg("lan_feed_ms").toInt();
        if (server.hasArg("lan_nozzle_temp")) candidate.lan_ams.nozzle_temp = server.arg("lan_nozzle_temp").toInt();
        if (!settings_lan_config_valid(candidate.lan_ams, pair)) {
            server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请输入有效 IPv4 地址、8 位字母数字访问码和打印机序列号；未配对时三个字段可全部留空\"}");
            return;
        }
    }
    if (!web_config_maintenance_required()) return;
    if (!settings_save_snapshot(candidate, &error)) {
        if (!error.isEmpty()) {
            server.send(400, "application/json", Json::message(false, error.c_str()));
            return;
        }
        server.send(500, "application/json", "{\"ok\":false,\"msg\":\"保存或回读校验失败，未切换通信配置，请重试\"}");
        return;
    }
    LOG_MAIN("[web] 打印机通信配置已保存：%s，重启生效", lan ? "局域网" : "BambuBus");
    server.send(200, "application/json", lan
        ? "{\"ok\":true,\"msg\":\"局域网配置已保存，重启后连接打印机，请等待配对状态\"}"
        : "{\"ok\":true,\"msg\":\"BambuBus 配置已保存，设备正在重启；请断电后按新引脚接线\"}");
    delay(300);
    ESP.restart();
}

/**
 * 设置是否暂停向打印机发送 BambuBus 回复
 * 接收和日志继续工作；状态仅在本次运行期间有效，重启后自动恢复
 */
static void handle_bus_pause() {
    if (!io_config_bus_enabled()) {
        server.send(409, "application/json", Json::message(false, "未配置有线 485 通信"));
        return;
    }
    if (!server.hasArg("paused") || !valid_number("paused", 0, 1)) {
        server.send(400, "application/json", Json::message(false, "暂停状态无效"));
        return;
    }
    const bool paused = server.arg("paused") == "1";
    BambuBus_set_manual_paused(paused);
    server.send(200, "application/json", paused
        ? "{\"ok\":true,\"paused\":true}"
        : "{\"ok\":true,\"paused\":false}");
}

/**
 * 接收已确认的 485 模块测试请求
 * 测试由主循环执行，已受理返回 202，未配置有线接线、已有测试、总线有活动或通信已暂停时返回 409
 */
static void handle_rs485_test() {
    switch (BambuBus_start_rs485_test()) {
        case BambuBusRs485TestStart::accepted:
            server.send(202, "application/json", "{\"ok\":true}");
            return;
        case BambuBusRs485TestStart::unconfigured:
            server.send(409, "application/json", Json::message(false, "未配置 485"));
            return;
        case BambuBusRs485TestStart::already_running:
            server.send(409, "application/json", Json::message(false, "485 模块测试已在运行"));
            return;
        case BambuBusRs485TestStart::bus_active:
            server.send(409, "application/json", Json::message(false, "检测到总线活动，请先断开和打印机连接"));
            return;
        case BambuBusRs485TestStart::communication_paused:
            server.send(409, "application/json", Json::message(false, "请先恢复 485 通信"));
            return;
    }
}

/**
 * 提交局域网当前装料通道确认
 * 仅在已配对且允许维护时接受有效通道或 -1；实际状态更新交给主循环，不启动电机
 */
static void handle_lan_channel() {
    if (!server.hasArg("channel") || !valid_number("channel", -1, active_channel_count() - 1)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"当前装料通道无效\"}");
        return;
    }
    if (!lan_ams_enabled() || !lan_ams_status().paired) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"请先完成局域网配对\"}");
        return;
    }
    if (!web_config_maintenance_required()) return;
    const int channel = server.arg("channel").toInt();
    if ((channel >= 0 && !BMCU_channel_motor_ready(channel)) || !lan_ams_request_channel(channel)) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"通道未配置或局域网换料正在处理，请稍后重试\"}");
        return;
    }
    server.send(202, "application/json", "{\"ok\":true,\"msg\":\"通道确认请求已提交，不会启动电机\"}");
}

/**
 * 提交局域网换料停止请求
 * 不在 Web 回调中停车，由主循环取消换料并清除当前通道确认
 */
static void handle_lan_cancel() {
    if (!lan_ams_enabled()) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"当前未启用局域网换料\"}");
        return;
    }
    lan_ams_request_cancel();
    server.send(202, "application/json", "{\"ok\":true,\"msg\":\"停止请求已提交，请检查耗材后重新确认当前通道\"}");
}

/**
 * 回复本次设置请求的结果
 * @param status HTTP 状态码
 * @param message 提示文本
 */
static void reply_settings(const int status, const char *message) {
    server.send(status, "application/json", Json::message(status == 200, message));
}

/**
 * 保存候选快照并检查回读，失败时不更改运行配置
 * @param candidate 已校验过本次修改的设置快照
 * @param wiring 是否修改接线，若修改则执行完整接线与快照校验
 * @return 持久化成功时返回 true；否则向客户端发送错误
 */
static bool persist_settings(const SettingsData &candidate, const bool wiring = false) {
    String error;
    if (wiring ? settings_save_snapshot(candidate, &error) : settings_write_validated_snapshot(candidate)) return true;
    if (!error.isEmpty()) reply_settings(400, error.c_str());
    else reply_settings(500, "保存或回读校验失败，原配置仍生效");
    return false;
}

/**
 * 向 JSON 数组追加一路风扇的可编辑配置
 * @param out 目标 JSON 数组
 * @param fan 当前风扇配置
 */
static void append_fan_config(const JsonArray out, const FanConfig &fan) {
    const auto item = out.add<JsonObject>();
    item["name"] = fan.name;
    item["pin"] = fan.pin;
    item["enabled"] = fan.enabled;
    item["drive"] = static_cast<unsigned>(fan.drive);
    item["active_high"] = fan.active_high;
    item["print_duty"] = fan.print_duty;
    item["finish_minutes"] = fan.finish_minutes;
    item["finish_duty"] = fan.finish_duty;
    item["sensor"] = static_cast<unsigned>(fan.sensor);
    item["start_temp"] = fan.start_temp;
    item["stop_temp"] = fan.stop_temp;
    item["full_temp"] = fan.full_temp;
    item["min_duty"] = fan.min_duty;
    item["fault_full"] = fan.fault_full;
}

/**
 * 返回风扇配置、可用引脚和 PWM 资源
 * 引脚列表扣除其他功能占用，由网页按草稿配置过滤风扇间的重复分配
 */
static void handle_fans_get() {
    const auto &fans = fan_control_configs();
    JsonDocument doc;
    doc["revision"] = fans_revision;
    doc["pwm_capacity"] = hal_fan_pwm_capacity();
    const auto list = doc["fans"].to<JsonArray>();
    for (size_t i = 0; i < fans.count; ++i) append_fan_config(list, fans.entries[i]);
    const auto pins = doc["pins"].to<JsonArray>();
    for (int pin = 0; pin < PCF8575_VIRTUAL_PIN_LIMIT; ++pin) {
        if (!fan_pin_available(pin, FanDrive::Switch, IO_CONFIG, active_channel_count())) continue;
        auto item = pins.add<JsonObject>();
        item["id"] = pin;
        item["label"] = io_config_pin_label(pin);
        item["pwm"] = !IS_PCF8575_VIRTUAL_PIN(pin);
        item["warning_text"] = io_config_pin_warning_text(pin);
    }
    String json;
    if (!Json::write(doc, json)) return reply_settings(503, "内存不足，请稍后重试");
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", json);
}

/**
 * 返回实时风扇输出及 HA 状态
 * 把不可用的输出或温度写为 null，避免误报实际风扇状态
 */
static void handle_fans_status() {
    const auto &fans = fan_control_configs();
    const bool ha = home_assistant_fan_state().state != FanPrintState::Unavailable;
    JsonDocument doc;
    doc["revision"] = fans_revision;
    doc["ha"] = ha;
    const auto outputs = doc["outputs"].to<JsonArray>();
    for (size_t i = 0; i < fans.count; ++i) {
        const auto &fan = fans.entries[i];
        const auto [temperature_c, remaining_s, duty, reasons, ready, temperature_valid] = fan_control_status(fan);
        auto item = outputs.add<JsonObject>();
        item["pin"] = fan.pin;
        if (ready) item["duty"] = duty;
        else item["duty"] = nullptr;
        item["reasons"] = reasons;
        item["remaining_s"] = remaining_s;
        if (temperature_valid) item["temp"] = Json::round(temperature_c, 1);
        else item["temp"] = nullptr;
    }
    String json;
    if (!Json::write(doc, json)) return reply_settings(503, "内存不足，请稍后重试");
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", json);
}

/**
 * 解析一个固定范围的风扇整数字段
 * @param row 单路风扇 JSON 对象
 * @param key 字段名
 * @param value 通过校验后的目标配置字段
 * @param low 最小值
 * @param high 最大值
 * @return 字段存在且类型与范围正确时返回 true
 */
template <typename T>
static bool read_fan_number(const JsonVariantConst row, const char *key, T &value, const int low, const int high) {
    double number;
    if (!Json::number(row, key, number, low, high)) return false;
    value = static_cast<T>(number);
    return true;
}

/**
 * 解析风扇卡片一次提交的全部配置
 * @param body 单路风扇的 JSON 文本
 * @param fan 输出配置
 * @return 字段齐全且范围有效时返回 true
 * 每次只解析一路，避免多路风扇同时保存时积累 JSON 节点
 */
static bool parse_fan_config(const String &body, FanConfig &fan) {
    if (body.length() > 512) return false;
    JsonDocument doc;
    if (!Json::parse(doc, body.c_str(), body.length())) return false;
    const auto row = doc.as<JsonVariantConst>();
    String name;
    if (!Json::string(row, "name", name) || name.length() >= sizeof(fan.name) ||
        doc.as<JsonObjectConst>().size() != 14) return false;
    for (unsigned int i = 0; i < name.length(); ++i)
        if (static_cast<uint8_t>(name[i]) < 0x20 || name[i] == 0x7f) return false;
    copy_str(fan.name, sizeof(fan.name), name.c_str());
    return read_fan_number(row, "pin", fan.pin, 0, PCF8575_VIRTUAL_PIN_LIMIT - 1) &&
        read_fan_number(row, "enabled", fan.enabled, 0, 1) &&
        read_fan_number(row, "drive", fan.drive, 0, static_cast<int>(FanDrive::Pwm)) &&
        read_fan_number(row, "active_high", fan.active_high, 0, 1) &&
        read_fan_number(row, "print_duty", fan.print_duty, 0, 100) &&
        read_fan_number(row, "finish_minutes", fan.finish_minutes, 0, FAN_MAX_FINISH_MINUTES) &&
        read_fan_number(row, "finish_duty", fan.finish_duty, 1, 100) &&
        read_fan_number(row, "sensor", fan.sensor, 0, static_cast<int>(FanTempSource::Bmp280)) &&
        read_fan_number(row, "start_temp", fan.start_temp, FAN_MIN_TEMP, FAN_MAX_TEMP) &&
        read_fan_number(row, "stop_temp", fan.stop_temp, FAN_MIN_TEMP, FAN_MAX_TEMP) &&
        read_fan_number(row, "full_temp", fan.full_temp, FAN_MIN_TEMP, FAN_MAX_TEMP) &&
        read_fan_number(row, "min_duty", fan.min_duty, 1, 100) &&
        read_fan_number(row, "fault_full", fan.fault_full, 0, 1);
}

/**
 * 保存整个风扇列表，允许一次增删和修改多个接线
 * 校验网页配置代次、参数和全部候选接线，写入回读成功后时序参数即时生效，接线变更由主循环重启
 */
static void handle_fans_save() {
    const int count = server.args() - 1;
    int32_t revision;
    if (count < 0 || count > static_cast<int>(FAN_CONFIG_CAPACITY) || server.argName(0) != "revision" ||
        !parse_setting_number(server.arg(0), 0, INT32_MAX, revision))
        return reply_settings(400, "风扇配置无效");
    if (static_cast<uint32_t>(revision) != fans_revision)
        return reply_settings(409, "风扇配置已在其他页面更新，请重新加载后再编辑");

    FanConfigs fans;
    fans.count = count;
    if (fans.count) {
        fans.entries.reset(new (std::nothrow) FanConfig[fans.count]);
        if (!fans.entries) return reply_settings(503, "内存不足，请稍后重试");
    }
    for (int i = 0; i < count; ++i) {
        if (server.argName(i + 1) != "fan" || !parse_fan_config(server.arg(i + 1), fans.entries[i]))
            return reply_settings(400, "风扇参数无效");
    }
    const bool rewired = !fan_control_same_wiring(fans);
    if (rewired && !web_config_maintenance_required()) return;
    String error;
    if (!settings_save_snapshot(settings_snapshot(), &error, &fans)) {
        if (!error.isEmpty()) return reply_settings(400, error.c_str());
        return reply_settings(500, "保存或回读校验失败，原配置仍生效");
    }
    fans_revision = (fans_revision + 1u) & INT32_MAX;
    if (rewired) settings_restart_pending = true;
    else fan_control_apply_rules(std::move(fans));

    String json = "{\"ok\":true,\"revision\":" + String(fans_revision) + ",\"reboot\":" +
                  (rewired ? "true" : "false") + R"(,"msg":")" +
                  (rewired ? "风扇接线已保存，设备正在重启" : "风扇配置已保存") + "\"}";
    server.send(200, "application/json", json);
}

namespace {
    struct SettingsNumber {
        const char *key;
        int32_t &value;
        int low, high;
    };
}

/**
 * 解析本卡片的整数参数到候选快照，并记录已识别的字段数
 * @param fields 允许的字段、目标及范围
 * @param remaining 剩余字段数；全部解析后须为零以拒绝重复或未知字段
 * @param required 是否要求所有列出的字段都存在
 * @return 所有存在或必填的字段均有效时返回 true
 */
static bool parse_settings_numbers(const std::initializer_list<SettingsNumber> fields, int &remaining, const bool required = true) {
    for (const auto &field : fields) {
        if (!server.hasArg(field.key)) {
            if (required) return false;
            continue;
        }
        if (!parse_setting_number(server.arg(field.key), field.low, field.high, field.value)) return false;
        --remaining;
    }
    return true;
}

/**
 * 保存单个启用通道的状态或退料超时
 * @param timeout true 只接受 toN，false 只接受 cmN；N 为启用通道编号
 * 退料超时与项目预设共用秒数范围，保存成功后只调整该通道的计时，状态保存成功后只刷新该通道在线标记
 */
void web_config_save_channel_setting(const bool timeout) {
    if (server.args() == 1) {
        const String key = server.argName(0);
        for (int ch = 0; ch < active_channel_count(); ++ch) {
            if (key != String(timeout ? "to" : "cm") + ch) continue;
            int32_t value;
            if (!parse_setting_number(server.arg(0), timeout ? MIN_PULLBACK_TIMEOUT_S : CHANNEL_MODE_OFFLINE,
                                      timeout ? MAX_PULLBACK_TIMEOUT_S : CHANNEL_MODE_AUTO, value)) break;
            if (auto &current = timeout ? PULLBACK_TIMEOUT[ch] : CHANNEL_MODE[ch]; value != current) {
                SettingsData candidate = settings_snapshot();
                (timeout ? candidate.pullback_timeout[ch] : candidate.channel_mode[ch]) = value;
                const int previous = current;
                if (!persist_settings(candidate)) return;
                current = value;
                if (timeout) BMCU_apply_pullback_timeout(ch, static_cast<uint32_t>(previous) * 1000u);
                else BMCU_apply_channel_modes(ch);
            }
            return reply_settings(200, "参数已保存");
        }
    }
    reply_settings(400, timeout ? "请提交一个启用通道的退料时间（3～30 秒）" : "请提交一个启用通道的状态（0～2）");
}

/**
 * 检查新并发上限是否允许当前保留通道的动作继续
 * @param channels 保存后保留的通道数
 * @param limit 保存后的有效并发上限，离合模式固定为 1
 * @return 不需要停止动作即可保存时返回 true
 */
static bool settings_motor_limit_allowed(const int channels, const int limit) {
    int running = 0;
    for (int ch = 0; ch < min(channels, active_channel_count()); ++ch) {
        if (BMCU_motor_status(ch).direction && ++running > limit) {
            reply_settings(409, "请先停止部分电机，再降低并发上限");
            return false;
        }
    }
    return true;
}

/**
 * 保存进料和缓冲微动参数
 * 只提交参数配置卡片中的辅助进料时长、两类微动触发电平及缓冲触发延迟，不修改通道接线
 */
static void handle_parameter_save() {
    SettingsData candidate = settings_snapshot();
    int remaining = server.args();
    if (!remaining || !parse_settings_numbers({
        {"auto_ms", candidate.auto_load_ms, 0, MAX_PULSE_MS - 1},
        {"io_microswitch_active_level", candidate.io_config.microswitch_active_level, LOW, HIGH},
        {"buffer_switch_delay_ms", candidate.buffer_switch_delay_ms, 0, MAX_PULSE_MS - 1},
        {"io_buffer_switch_active_level", candidate.io_config.buffer_switch_active_level, LOW, HIGH},
    }, remaining) || remaining)
        return reply_settings(400, "参数配置字段或数值无效");
    if (candidate.auto_load_ms != AUTO_LOAD_MS ||
        candidate.buffer_switch_delay_ms != BUFFER_SWITCH_DELAY_MS ||
        candidate.io_config.microswitch_active_level != IO_CONFIG.microswitch_active_level ||
        candidate.io_config.buffer_switch_active_level != IO_CONFIG.buffer_switch_active_level) {
        if (!persist_settings(candidate)) return;
        const bool level_changed = candidate.io_config.microswitch_active_level != IO_CONFIG.microswitch_active_level ||
                                   candidate.io_config.buffer_switch_active_level != IO_CONFIG.buffer_switch_active_level;
        AUTO_LOAD_MS = candidate.auto_load_ms;
        BUFFER_SWITCH_DELAY_MS = candidate.buffer_switch_delay_ms;
        IO_CONFIG.microswitch_active_level = candidate.io_config.microswitch_active_level;
        IO_CONFIG.buffer_switch_active_level = candidate.io_config.buffer_switch_active_level;
        if (level_changed) BMCU_apply_io_config();
    }
    reply_settings(200, "参数已保存");
}

/**
 * 一次保存「通道设置」弹窗中的全局运行参数
 * 只合并本卡片的已提交字段；任一字段无效时整组不写入
 */
static void handle_channel_options_save() {
    SettingsData candidate = settings_snapshot();
    int remaining = server.args();
    if (!remaining || !parse_settings_numbers({
        {"motor_limit", candidate.motor_limit, 1, active_channel_count()},
        {"manual_ms", candidate.manual_pulse_ms, 1, MAX_PULSE_MS - 1},
        {"auto_ms", candidate.auto_load_ms, 0, MAX_PULSE_MS - 1},
        {"feed_stop_delay_ms", candidate.feed_stop_delay_ms, 0, MAX_PULSE_MS - 1},
        {"feed_stop_interval_ms", candidate.feed_stop_interval_ms, 0, MAX_PULSE_MS - 1},
    }, remaining, false) || remaining) return reply_settings(400, "通道设置字段或数值无效");
    if (candidate.motor_limit != MOTOR_LIMIT || candidate.manual_pulse_ms != MANUAL_PULSE_MS ||
        candidate.auto_load_ms != AUTO_LOAD_MS || candidate.feed_stop_delay_ms != FEED_STOP_DELAY_MS ||
        candidate.feed_stop_interval_ms != FEED_STOP_INTERVAL_MS) {
        if (candidate.motor_limit != MOTOR_LIMIT &&
            !settings_motor_limit_allowed(active_channel_count(), IO_CONFIG.clutch_enabled ? 1 : candidate.motor_limit)) return;
        if (!persist_settings(candidate)) return;
        MOTOR_LIMIT = candidate.motor_limit;
        MANUAL_PULSE_MS = candidate.manual_pulse_ms;
        AUTO_LOAD_MS = candidate.auto_load_ms;
        FEED_STOP_DELAY_MS = candidate.feed_stop_delay_ms;
        FEED_STOP_INTERVAL_MS = candidate.feed_stop_interval_ms;
    }
    reply_settings(200, "参数已保存");
}

/**
 * 校验候选通道与五通接线及当前生效的总线冲突
 * @param candidate 待保存的接线
 * @param channels 候选接线的启用通道数
 * @return 接线合法时返回 true，否则向网页回复具体冲突
 */
static bool settings_wiring_valid(const IoConfig &candidate, const int channels) {
    String error;
    if (io_config_validate(candidate, channels, &error)) return true;
    reply_settings(400, error.c_str());
    return false;
}

/**
 * 解析通道配置卡片的全部启用通道引脚
 * @param io 候选接线，只覆盖提交的引脚
 * @param channels 候选启用通道数
 * @param remaining 尚未匹配的字段数
 * @return 生效模式和传感器引脚齐全且有效时返回 true
 * 未生效的驱动接线允许保留草稿，仍须满足存储范围；不读写五通总微动引脚
 */
static bool parse_channel_wiring(IoConfig &io, const int channels, int &remaining) {
    for (int direction = 0; direction < 2; ++direction) {
        const char *key = direction ? "io_shared_mb" : "io_shared_mf";
        if (!server.hasArg(key)) {
            if (io.clutch_enabled) return false;
            continue;
        }
        int pin;
        if (!parse_motor_io_pin(key, pin, io.clutch_enabled)) return false;
        io.shared_motor[direction] = pin;
        --remaining;
    }
    enum PinField { forward, reverse, clutch, feed_switch, buffer_switch, hall };
    for (int ch = 0; ch < channels; ++ch) {
        int32_t *const pins[] = {&io.motor[ch][0], &io.motor[ch][1], &io.clutch[ch], &io.microswitch[ch],
                                 &io.buffer_switch[ch], &io.hall[ch]};
        for (int field = forward; field <= hall; ++field) {
            constexpr char *const keys[] = {"io_mf", "io_mb", "io_clutch", "io_sw", "io_buffer", "io_h"};
            char key[16];
            snprintf(key, sizeof(key), "%s%d", keys[field], ch);
            const bool driven = field == clutch ? io.clutch_enabled : !io.clutch_enabled;
            if (!server.hasArg(key)) {
                if (field >= feed_switch || driven) return false;
                continue;
            }
            int pin;
            const bool valid = field <= clutch ? parse_motor_io_pin(key, pin, driven) :
                parse_io_pin(key, pin, true) && (field != hall || io_config_hall_pin_available(pin, true));
            if (!valid) return false;
            *pins[field] = pin;
            --remaining;
        }
    }
    return remaining == 0;
}

/**
 * 保存 AMS 数量、离合与通道接线；微动触发电平由参数配置接口保存，兼容旧页面的可选提交
 * 变更引脚或扩充通道须空闲；仅缩减数量时保留剩余通道的动作，并由主循环处理停用通道
 */
static void handle_channel_wiring_save() {
    SettingsData candidate = settings_snapshot();
    auto &io = candidate.io_config;
    int remaining = server.args();
    if (!parse_settings_numbers({
        {"ams", candidate.ams_count, 1, BMCU_max_ams_count()},
        {"io_clutch_enabled", io.clutch_enabled, 0, 1},
        {"io_clutch_active_level", io.clutch_active_level, LOW, HIGH},
        {"io_clutch_engage_ms", io.clutch_engage_ms, 0, MAX_CLUTCH_DELAY_MS},
        {"io_clutch_release_ms", io.clutch_release_ms, 0, MAX_CLUTCH_DELAY_MS},
    }, remaining) || !parse_settings_numbers({
        {"io_microswitch_active_level", io.microswitch_active_level, LOW, HIGH},
        {"io_buffer_switch_active_level", io.buffer_switch_active_level, LOW, HIGH},
    }, remaining, false) || !parse_channel_wiring(io, candidate.ams_count * 4, remaining))
        return reply_settings(400, "请提交完整的通道接线");
    const int channels = candidate.ams_count * 4;
    const bool rewired = memcmp(&io, &IO_CONFIG, sizeof(io)) != 0;
    if (rewired || candidate.ams_count != AMS_COUNT) {
        if (!settings_wiring_valid(io, channels)) return;
        if ((rewired || candidate.ams_count > AMS_COUNT) && !web_config_maintenance_required()) return;
        candidate.motor_limit = min(MOTOR_LIMIT, channels);
        if (!settings_motor_limit_allowed(channels, io.clutch_enabled ? 1 : candidate.motor_limit) ||
            !persist_settings(candidate, true)) return;
        AMS_COUNT = candidate.ams_count;
        MOTOR_LIMIT = candidate.motor_limit;
        IO_CONFIG = io;
        BMCU_apply_io_config();
    }
    reply_settings(200, "参数已保存");
}

/**
 * 保存五通总微动引脚、电平及补料和暂停参数
 * 改线时与生效通道接线交叉校验；只在引脚或电平变更时提交主循环应用请求
 */
static void handle_total_switch_save() {
    SettingsData candidate = settings_snapshot();
    int remaining = server.args(), pin;
    if (!parse_settings_numbers({
        {"total_switch_active_level", candidate.total_switch_active_level, LOW, HIGH},
        {"total_switch_feed_ms", candidate.total_switch_feed_ms, 1, MAX_PULSE_MS - 1},
        {"total_switch_repeat", candidate.total_switch_repeat, 0, 1},
        {"total_switch_pause_timeout_s", candidate.total_switch_pause_timeout_s, MIN_TOTAL_SWITCH_PAUSE_TIMEOUT_S, MAX_TOTAL_SWITCH_PAUSE_TIMEOUT_S},
    }, remaining) || !parse_settings_numbers({
        {"total_switch_interval_ms", candidate.total_switch_interval_ms, 1, MAX_PULSE_MS - 1},
    }, remaining, candidate.total_switch_repeat != 0) || remaining != 1 || !parse_io_pin("io_switch", pin, true))
        return reply_settings(400, "五通总微动接线或参数无效");
    const bool rewired = pin != IO_CONFIG.switch_pin;
    const bool level_changed = candidate.total_switch_active_level != TOTAL_SWITCH_ACTIVE_LEVEL;
    if (rewired || level_changed || candidate.total_switch_feed_ms != TOTAL_SWITCH_FEED_MS ||
        candidate.total_switch_repeat != TOTAL_SWITCH_REPEAT || candidate.total_switch_interval_ms != TOTAL_SWITCH_INTERVAL_MS ||
        candidate.total_switch_pause_timeout_s != TOTAL_SWITCH_PAUSE_TIMEOUT_S) {
        candidate.io_config.switch_pin = pin;
        if (rewired && (!settings_wiring_valid(candidate.io_config, active_channel_count()) || !web_config_maintenance_required())) return;
        if (!persist_settings(candidate, rewired)) return;
        IO_CONFIG.switch_pin = pin;
        TOTAL_SWITCH_ACTIVE_LEVEL = candidate.total_switch_active_level;
        TOTAL_SWITCH_FEED_MS = candidate.total_switch_feed_ms;
        TOTAL_SWITCH_REPEAT = candidate.total_switch_repeat != 0;
        TOTAL_SWITCH_INTERVAL_MS = candidate.total_switch_interval_ms;
        TOTAL_SWITCH_PAUSE_TIMEOUT_S = candidate.total_switch_pause_timeout_s;
        if (rewired || level_changed) BMCU_apply_io_config();
    }
    reply_settings(200, "参数已保存");
}

/**
 * 原子保存一台 AMS 的序列号后缀和版本，保留其他 AMS 身份
 */
static void handle_ams_identity_save() {
    if (server.args() != 3 || !server.hasArg("ams_index") || !valid_number("ams_index", 0, AMS_IDENTITY_COUNT - 1) ||
        !server.hasArg("serial") || !server.hasArg("ams_version")) return reply_settings(400, "请提交 AMS 编号、序列号和版本");
    const int index = server.arg("ams_index").toInt();
    const String serial = server.arg("serial"), version = server.arg("ams_version");
    int parsed[4];
    if (!serial.c_str() || serial.length() != strlen(serial.c_str()) || !settings_custom_serial_valid(serial.c_str()) ||
        !version.c_str() || version.length() != strlen(version.c_str()) || !settings_parse_ams_version(version.c_str(), parsed))
        return reply_settings(400, "序列号后缀须为空或 12 位大写十六进制，版本须为 0～255 的四段数字");
    if (serial != CUSTOM_SERIAL[index] || memcmp(parsed, AMS_VERSION[index], sizeof(parsed)) != 0) {
        SettingsData candidate = settings_snapshot();
        memset(candidate.custom_serial[index], 0, CUSTOM_SERIAL_LENGTH);
        memcpy(candidate.custom_serial[index], serial.c_str(), serial.length());
        memcpy(candidate.ams_version[index], parsed, sizeof(parsed));
        if (!persist_settings(candidate)) return;
        copy_str(CUSTOM_SERIAL[index], sizeof(CUSTOM_SERIAL[index]), serial.c_str());
        memcpy(AMS_VERSION[index], parsed, sizeof(parsed));
    }
    reply_settings(200, "参数已保存");
}

/**
 * 独立保存 BambuBus 原始报文日志开关
 */
static void handle_bus_log_save() {
    const String value = server.arg("buslog");
    if (server.args() != 1 || (value != "0" && value != "1")) return reply_settings(400, "日志开关须为 0 或 1");
    if (const int enabled = value == "1"; enabled != BUS_LOG_ENABLE) {
        SettingsData candidate = settings_snapshot();
        candidate.bus_log_enable = enabled;
        if (!persist_settings(candidate)) return;
        BUS_LOG_ENABLE = enabled;
        LOG_MAIN("[web] BambuBus 原始报文日志已%s", enabled ? "启用" : "关闭");
    }
    reply_settings(200, "参数已保存");
}

/**
 * 校验电机就绪状态并提交限时点动请求
 * @param motor 已校验的通道编号
 * @param dir 方向：1 进料、-1 退料
 * @param duration_ms 固件确定的运行时长，单位毫秒
 * @return 已排队时返回 true；失败时回复错误并返回 false
 * 驱动未就绪时按当前模式区分共享电机、通道离合接线缺失和所属扩展芯片离线
 * 网页记录请求被拒绝的原因；已排队的任务及实际启停由电机调度记录
 */
static bool queue_web_motor_pulse(const int motor, const int dir, const int duration_ms) {
    const char *direction_name = dir > 0 ? "进料" : "退料";
    if (!BMCU_channel_motor_ready(motor)) {
        const bool clutch = IO_CONFIG.clutch_enabled != 0;
        const int32_t *pins = clutch ? IO_CONFIG.shared_motor : IO_CONFIG.motor[motor];
        String error;
        if (pins[0] == PIN_NONE || pins[1] == PIN_NONE)
            error = clutch ? "共享电机的进料或退料 IO 未配置，请先到电机引脚设置中补全" :
                             "该通道的进料或退料 IO 未配置，请先到电机引脚设置中补全";
        else if (clutch && IO_CONFIG.clutch[motor] == PIN_NONE)
            error = "该通道的离合 IO 未配置，请先到电机引脚设置中补全";
        for (int direction = 0; !error.length() && direction < 2; ++direction)
            if (IS_PCF8575_VIRTUAL_PIN(pins[direction]) && !PCF8575_pin_is_online(pins[direction]))
                error = String(clutch ? "共享电机" : "该通道电机") + "的 " + io_config_pin_label(pins[direction]) +
                        " 所属 PCF8575 已离线，请检查扩展模块接线和供电";
        for (int channel = 0; clutch && !error.length() && channel < active_channel_count(); ++channel)
            if (IS_PCF8575_VIRTUAL_PIN(IO_CONFIG.clutch[channel]) && !PCF8575_pin_is_online(IO_CONFIG.clutch[channel]))
                error = "通道 " + String(channel + 1) + " 离合的 " + io_config_pin_label(IO_CONFIG.clutch[channel]) +
                        " 所属 PCF8575 已离线，无法确认离合释放，请检查扩展模块接线和供电";
        if (!error.length()) error = "该通道暂不可用，请重新读取设置和设备状态后重试";
        LOG_MAIN("[web] 通道 %d 手动%s未受理，原因=%s", motor + 1, direction_name, error.c_str());
        server.send(409, "application/json", Json::message(false, error.c_str()));
        return false;
    }
    if (!BMCU_manual_pulse(motor, dir, duration_ms)) {
        const char *reason = lan_ams_busy() ? "局域网换料中" : "通道已占用或有停止请求";
        LOG_MAIN("[web] 通道 %d 手动%s未受理，原因=%s", motor + 1, direction_name, reason);
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"通道正在运行、停止或已排队\"}");
        return false;
    }
    return true;
}

/**
 * 处理手动进料、退料或停止请求
 * 进退料使用当前已保存的手动时长，不接受客户端指定时长，避免旧网页把普通退料误当作检测；旧网页的停止请求仍兼容
 * 停止保留打印机协议动作和回复，重复进料不重启电机；收到有效非进料动作及新的进料请求后才恢复，手动点动仍可用
 */
void web_config_handle_manual_motor() {
    if (!server.hasArg("motor") || !server.hasArg("dir") ||
        !valid_number("motor", 0, BMCU_motor_count() - 1) || !valid_number("dir", -1, 1)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"电机编号或方向无效\"}");
        return;
    }
    const int motor = server.arg("motor").toInt(), dir = server.arg("dir").toInt();
    if (!dir) {
        BMCU_request_stop_motor(motor);
        LOG_MAIN("[web] 已请求停止通道 %d", motor + 1);
        server.send(202, "application/json", "{\"ok\":true,\"msg\":\"停止请求已提交\"}");
        return;
    }
    if (server.hasArg("duration")) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请刷新页面，手动点动时长由设备设置决定\"}");
        return;
    }
    if (queue_web_motor_pulse(motor, dir, MANUAL_PULSE_MS))
        server.send(202, "application/json", "{\"ok\":true,\"msg\":\"已排队\"}");
}

/**
 * 提交退料时间检测请求
 * 只接受通道编号，退料限时由固件的点动上限决定，网页用回复的时长计算检测结果
 */
static void handle_pullback_test() {
    if (server.args() != 1 || !server.hasArg("motor") || !valid_number("motor", 0, BMCU_motor_count() - 1)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请指定有效的退料检测通道\"}");
        return;
    }
    constexpr int duration_ms = MAX_PULSE_MS - 1;
    if (queue_web_motor_pulse(server.arg("motor").toInt(), -1, duration_ms))
        server.send(202, "application/json", "{\"ok\":true,\"msg\":\"已排队\",\"duration_ms\":" + String(duration_ms) + "}");
}

/**
 * 处理 WiFi 配网请求
 * 保留 AP 的同时尝试连接目标路由，按指示灯开关显示连接快闪或成功常亮，成功后保存凭据并重启，失败则恢复原网络或提示重试
 * 返回 IPv4 和此时已就绪的 IPv6 地址供网页跳转，不等待 IPv6 分配
 */
static void handle_wifi_save() {
    if (!web_config_maintenance_required()) return;
    String ssid = server.arg("ssid");
    const String pass = server.arg("pass");
    ssid.trim();

    if (ssid.length() == 0) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"SSID 不能为空\"}");
        return;
    }
    if (pass.length() > 0 && pass.length() < 8) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"WPA 密码至少 8 位\"}");
        return;
    }

    if (server.hasArg("mdns")) {
        String normalized;
        if (!normalize_mdns_name(server.arg("mdns"), normalized)) {
            server.send(400, "application/json",
                        "{\"ok\":false,\"msg\":\"mDNS 名称仅支持 1-32 位字母、数字和连字符，且首尾不能是连字符\"}");
            return;
        }
        if (!save_mdns_name(normalized)) {
            server.send(500, "application/json", "{\"ok\":false,\"msg\":\"mDNS 名称保存失败，请重试\"}");
            return;
        }
    }

    LOG_MAIN("[web] 正在连接 WiFi '%s' ...", ssid.c_str());

    // 保留 AP，同时尝试连路由器：失败也不至于失联
    wifi_set_mode(WIFI_AP_STA);
    wifi_failure_led_active = false;
    WiFi.begin(ssid.c_str(), pass.c_str());
    wifi_indicator_run(HalWifiLedState::connecting);

    const uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < STA_TIMEOUT_MS) {
        hal_watchdog_feed();
        wifi_indicator_run(HalWifiLedState::connecting);
        delay(100);
    }

    if (WiFi.status() == WL_CONNECTED) {
        wifi_indicator_run(HalWifiLedState::connected);
        save_wifi_creds(ssid.c_str(), pass.c_str());
        String ip = WiFi.localIP().toString();
        LOG_MAIN("[web] WiFi 连接成功，IP = %s，重启切换为 STA 模式", ip.c_str());
        JsonDocument doc;
        doc["ok"] = true;
        doc["ip"] = ip;
        append_sta_ipv6(doc.to<JsonObject>(), true);
        doc["msg"] = "配网成功，设备即将重启";
        String body;
        Json::write(doc, body);
        server.send(200, "application/json", body);
        delay(1000);
        ESP.restart();
        return;
    }

    // 失败：STA 模式立即恢复原网络，AP 模式继续按间隔重试已保存的网络
    if (!ap_mode && sta_ssid[0]) {
        WiFi.disconnect();
        start_sta_connect();
    } else {
        schedule_sta_retry();
        if (!sta_ssid[0]) {
            wifi_failure_led_active = true;
            wifi_failure_led_deadline = millis() + 6000;
        }
    }

    wifi_indicator_run();

    LOG_MAIN("[web] WiFi 连接失败: %s", ssid.c_str());
    server.send(200, "application/json",
                "{\"ok\":false,\"msg\":\"连接失败，请确认 SSID / 密码，且路由器为 2.4GHz\"}");
}

/**
 * 处理 WiFi 指示灯开关请求
 * 校验并保存开关，成功后立即刷新灯效和 WebSocket 状态缓存
 */
static void handle_wifi_led_save() {
    const String value = server.arg("enabled");
    if (value != "0" && value != "1") {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"指示灯开关仅支持 0 或 1\"}");
        return;
    }
    if (!save_wifi_led_enabled(value == "1")) {
        server.send(500, "application/json", "{\"ok\":false,\"msg\":\"WiFi 指示灯设置保存失败，请重试\"}");
        return;
    }

    wifi_indicator_run();
    server.send(200, "application/json", wifi_led_enabled
                ? "{\"ok\":true,\"wifi_led_enabled\":true,\"msg\":\"WiFi 指示灯已开启\"}"
                : "{\"ok\":true,\"wifi_led_enabled\":false,\"msg\":\"WiFi 指示灯已关闭\"}");
}

/**
 * 读取或保存网页项目名，不触发通用设置保存
 * POST 仅接受一个 project_name 字段，去掉首尾空白后为空则恢复默认；返回当前名称，无需重启
 */
static void handle_project_name() {
    if (server.method() == HTTP_POST) {
        if (server.args() != 1 || server.argName(0) != PROJECT_NAME_KEY) {
            server.send(400, "application/json", Json::message(false, "请只提交项目名"));
            return;
        }
        String name = server.arg(PROJECT_NAME_KEY);
        const bool bad_string = !name.c_str() || name.length() != strlen(name.c_str());
        name.trim();
        if (bad_string || name.length() > PROJECT_NAME_MAX || !valid_project_name(name.c_str())) {
            server.send(400, "application/json", Json::message(false, "项目名须为有效 UTF-8、无控制字符且不超过 128 字节"));
            return;
        }
        if (!save_project_name(name.isEmpty() ? DEFAULT_PROJECT_NAME : name.c_str())) {
            server.send(500, "application/json", Json::message(false, "项目名保存失败，请重试"));
            return;
        }
    }
    JsonDocument doc;
    doc["ok"] = true;
    doc["project_name"] = project_name;
    String body;
    Json::write(doc, body);
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", body);
}

/**
 * 处理忘记 WiFi 请求
 * 清除凭据和 mDNS 名称，保留指示灯设置与网页项目名并重启进入配网模式
 */
static void handle_wifi_forget() {
    if (!web_config_maintenance_required()) return;
    forget_wifi_creds();
    LOG_MAIN("[web] 已清除 WiFi 凭据，重启后进入配网模式");
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已忘记网络，设备重启中\"}");
    delay(300);
    ESP.restart();
}

/**
 * 处理 WiFi 扫描请求
 * 异步启动扫描；扫描未完成时返回 scanning，完成后返回 SSID、信号强度和加密状态列表
 */
static void handle_scan() {
    const int n = WiFi.scanComplete();
    if (n < 0) {
        if (n == WIFI_SCAN_FAILED) WiFi.scanNetworks(true);
        server.send(200, "application/json", "{\"scanning\":true}");
        return;
    }
    JsonDocument doc;
    const auto list = doc.to<JsonArray>();
    for (int i = 0; i < n; i++) {
        auto item = list.add<JsonObject>();
        item["ssid"] = WiFi.SSID(i);
        item["rssi"] = WiFi.RSSI(i);
        item["enc"] = WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? 0 : 1;
    }
    String j;
    Json::write(doc, j);
    WiFi.scanDelete();
    server.send(200, "application/json", j);
}

/**
 * 处理日志读取请求
 * both=1 时一次读取两路日志，以主板字节块、总线字节块顺序返回，头部携带长度和独立游标
 * 发送缓冲按请求分配，后台检查期间缩小分块以给 TLS 握手留出内存；日志仍按游标连续读取
 * 合并读取支持启动标识、清空位图和抓取边界；旧单通道接口仍供已有客户端使用
 * 单通道请求未指定或传入无效通道时默认读取主板日志
 */
static void handle_log() {
    const size_t capacity = ota_check_running() ? 4096 : LOG_PULL_MAX;
    const std::unique_ptr<char[]> storage(new (std::nothrow) char[capacity + 64]);
    if (!storage) {
        server.send(503, "application/json", "{\"ok\":false,\"msg\":\"内存不足，请稍后重试读取日志\"}");
        return;
    }
    char *buf = storage.get();
    static const String boot_id = String(esp_random(), HEX) + String(esp_random(), HEX);
    if (server.arg("both") == "1") {
        const size_t chunk = capacity / 2;
        const bool reset = server.hasArg("boot") && server.arg("boot") != boot_id;
        const unsigned clear_mask = server.hasArg("clear_mask") ? server.arg("clear_mask").toInt() & 3 : 0;
        uint32_t seq[2] = {
            reset ? 0U : strtoul(server.arg("main_seq").c_str(), nullptr, 10),
            reset ? 0U : strtoul(server.arg("bus_seq").c_str(), nullptr, 10)
        };
        for (int channel = 0; channel < LOG_CH_COUNT; channel++) {
            if (clear_mask & (1U << channel)) {
                log_bus_clear(channel);
                seq[channel] = log_bus_total(channel);
            }
        }
        const uint32_t boundary = log_bus_total(LOG_CH_BUS);
        const uint32_t uptime = millis();
        uint32_t dropped[2] = {};
        const size_t main_len = log_bus_read(LOG_CH_MAIN, &seq[0], buf, chunk + 1, &dropped[0]);
        const size_t bus_len = log_bus_read(LOG_CH_BUS, &seq[1], buf + chunk + 1, chunk + 1, &dropped[1]);
        server.sendHeader("X-Log-Boot", boot_id);
        server.sendHeader("X-Uptime-Ms", String(uptime));
        server.sendHeader("X-Log-Main-Length", String(main_len));
        server.sendHeader("X-Log-Bus-Length", String(bus_len));
        server.sendHeader("X-Log-Main-Seq", String(seq[0]));
        server.sendHeader("X-Log-Bus-Seq", String(seq[1]));
        server.sendHeader("X-Log-Main-Total", String(log_bus_total(LOG_CH_MAIN)));
        server.sendHeader("X-Log-Bus-Total", String(log_bus_total(LOG_CH_BUS)));
        server.sendHeader("X-Log-Main-Dropped", String(dropped[0]));
        server.sendHeader("X-Log-Bus-Dropped", String(dropped[1]));
        server.sendHeader("X-Log-Boundary", String(boundary));
        server.sendHeader("Cache-Control", "no-store");
        server.setContentLength(main_len + bus_len);
        server.send(200, "application/octet-stream", "");
        if (main_len) server.sendContent(buf, main_len);
        if (bus_len) server.sendContent(buf + chunk + 1, bus_len);
        return;
    }
    int ch = server.hasArg("ch") ? server.arg("ch").toInt() : static_cast<long>(LOG_CH_MAIN);
    if (ch < 0 || ch >= LOG_CH_COUNT) ch = LOG_CH_MAIN;

    if (server.hasArg("clear")) {
        log_bus_clear(ch);
        server.sendHeader("X-Log-Seq", String(log_bus_total(ch)));
        server.sendHeader("X-Uptime-Ms", String(millis()));
        server.sendHeader("Cache-Control", "no-store");
        server.send(200, "text/plain; charset=utf-8", "");
        return;
    }

    uint32_t seq = server.hasArg("seq") ? strtoul(server.arg("seq").c_str(), nullptr, 10) : 0;

    const size_t length = log_bus_read(ch, &seq, buf, capacity + 64);

    server.sendHeader("X-Log-Seq", String(seq));
    server.sendHeader("X-Uptime-Ms", String(millis()));
    server.sendHeader("Cache-Control", "no-store");
    if (server.hasArg("dl")) {
        server.sendHeader("Content-Disposition",
                          ch == LOG_CH_BUS ? "attachment; filename=bambubus.log"
                                           : "attachment; filename=main.log");
    }
    server.setContentLength(length);
    server.send(200, "text/plain; charset=utf-8", "");
    if (length) server.sendContent(buf, length);
}

/**
 * 处理设备重启请求
 * 在维护状态下回复成功并重启设备
 */
static void handle_reboot() {
    if (!web_config_maintenance_required()) return;
    LOG_MAIN("[web] 收到重启指令");
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"设备正在重启\"}");
    settings_restart_pending = true;
}

/**
 * 保存默认设置及空风扇列表
 * @return 默认配置写入并回读一致时返回 true
 * 生成快照后立即还原运行期设置，由重启应用完整默认配置
 */
static bool save_default_settings() {
    const SettingsData previous = settings_snapshot();
    settings_reset_to_defaults();
    const SettingsData defaults = settings_snapshot();
    settings_restore_snapshot(previous);
    const FanConfigs no_fans;
    return settings_save_snapshot(defaults, nullptr, &no_fans);
}

/**
 * 处理恢复出厂设置请求
 * 恢复默认参数与网页项目名、清除 HA 与 WiFi 凭据并重启；HA 清除失败时保留运行配置并报告错误
 */
static void handle_factory_reset() {
    if (!web_config_maintenance_required()) return;
    if (!home_assistant_reset()) {
        server.send(500, "application/json", "{\"ok\":false,\"msg\":\"HA 配置清除失败，请重试\"}");
        return;
    }
    if (!save_default_settings())
        return reply_settings(500, "设备配置保存或回读校验失败，请重试");
    forget_wifi_creds(true);
    LOG_MAIN("[web] 已恢复出厂设置（含 WiFi 与 HA 凭据），即将重启");
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已恢复默认，设备重启中\"}");
    settings_restart_pending = true;
}

/**
 * 恢复默认配置并保留 WiFi 设置
 * 维护状态下生成默认快照，写入并回读校验成功后重启；保留独立存放的 WiFi、mDNS、HA 配置与网页项目名
 */
static void handle_config_reset() {
    if (!web_config_maintenance_required()) return;
    if (!save_default_settings()) {
        server.send(500, "application/json",
                    "{\"ok\":false,\"msg\":\"保存或回读校验失败，当前运行配置未改变，请重试\"}");
        return;
    }
    LOG_MAIN("[web] 已恢复默认配置（保留 WiFi），即将重启");
    server.send(200, "application/json",
                "{\"ok\":true,\"msg\":\"已恢复默认配置，WiFi 已保留，设备重启中\"}");
    settings_restart_pending = true;
}

// 配网模式下的强制门户：任何未知请求都跳回首页
/**
 * 处理未匹配的 HTTP 请求
 * 配网模式下跳转到强制门户首页，STA 模式下返回 404
 */
static void handle_not_found() {
    if (ap_mode) {
        server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
        server.send(302, "text/plain", "");
    } else {
        server.send(404, "text/plain", "Not Found");
    }
}

/**
 * 为本地预览的 API 请求添加跨域许可并处理预检
 * @param request 当前 HTTP 请求
 * @param next 后续路由处理回调
 * @return 预检已处理或后续路由的处理结果
 * 仅允许 HTTP localhost 和 127.0.0.1 来源及可选数字端口，暴露日志响应头；预检不执行实际接口
 */
static bool handle_local_preview_cors(WebServer &request, Middleware::Callback next) {
    if (!request.uri().startsWith("/api/")) return next();
    const String origin = request.header("Origin");
    const String local_origins[] = {"http://localhost", "http://127.0.0.1"};
    bool allowed = false;
    for (const String &local_origin : local_origins) {
        if (origin == local_origin) {
            allowed = true;
            break;
        }
        if (!origin.startsWith(local_origin + ":")) continue;
        const String port = origin.substring(local_origin.length() + 1);
        if (port.isEmpty() || port.length() > 5) continue;
        size_t i = 0;
        for (; i < port.length(); ++i) {
            if (port[i] < '0' || port[i] > '9') break;
        }
        if (i == port.length() && port.toInt() <= 65535) {
            allowed = true;
            break;
        }
    }
    if (!allowed) return next();
    request.sendHeader("Access-Control-Allow-Origin", origin);
    request.sendHeader("Vary", "Origin");
    request.sendHeader("Access-Control-Expose-Headers", "*");
    if (request.method() == HTTP_OPTIONS) {
        request.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        request.sendHeader("Access-Control-Allow-Headers", "Content-Type");
        request.send(204, "text/plain", "");
        return true;
    }
    return next();
}

/**
 * 注册 Web 路由与 localhost、127.0.0.1 预览跨域处理
 * 把首页、PWA 静态资源、状态、项目名、设置、接线、485 测试、局域网换料、电机、WiFi、日志、重启、恢复默认配置和恢复出厂绑定到处理函数，并委托 HA 与 OTA 模块注册路由
 */
static void setup_routes() {
    const char *headers[] = {"Origin"};
    server.collectHeaders(headers, 1);
    server.addMiddleware(handle_local_preview_cors);
    server.on("/", HTTP_GET, handle_root);
    server.on("/index.html", HTTP_GET, handle_root);
    for (const auto & i : WEB_ASSETS) {
        const WebAsset *asset = &i;
        server.on(asset->path, HTTP_GET, [asset]() { handle_web_asset(*asset); });
    }
    server.on("/api/status", HTTP_GET, handle_status);
    home_assistant_register_routes(server);
    server.on("/api/ws-token", HTTP_GET, handle_ws_token);
    server.on("/api/hall", HTTP_GET, handle_hall);
    server.on("/api/hall/detection", HTTP_POST, handle_hall_detection_save);
    server.on("/api/settings", HTTP_GET, handle_settings_get);
    server.on("/api/fans", HTTP_GET, handle_fans_get);
    server.on("/api/fans", HTTP_POST, handle_fans_save);
    server.on("/api/fans/status", HTTP_GET, handle_fans_status);
    server.on("/api/channel/mode", HTTP_POST, []() { web_config_save_channel_setting(false); });
    server.on("/api/channel/timeout", HTTP_POST, []() { web_config_save_channel_setting(true); });
    server.on("/api/parameters", HTTP_POST, handle_parameter_save);
    server.on("/api/channel/options", HTTP_POST, handle_channel_options_save);
    server.on("/api/channel/wiring", HTTP_POST, handle_channel_wiring_save);
    server.on("/api/total-switch", HTTP_POST, handle_total_switch_save);
    server.on("/api/ams/identity", HTTP_POST, handle_ams_identity_save);
    server.on("/api/log/bus", HTTP_POST, handle_bus_log_save);
    server.on("/api/project-name", HTTP_GET, handle_project_name);
    server.on("/api/project-name", HTTP_POST, handle_project_name);
    server.on("/api/projects", HTTP_GET, handle_projects_get);
    server.on("/api/projects", HTTP_POST, handle_project_save);
    server.on("/api/bus", HTTP_POST, handle_bus_save);
    server.on("/api/bus/pause", HTTP_POST, handle_bus_pause);
    server.on("/api/bus/test", HTTP_POST, handle_rs485_test);
    server.on("/api/lan/channel", HTTP_POST, handle_lan_channel);
    server.on("/api/lan/cancel", HTTP_POST, handle_lan_cancel);
    server.on("/api/pcf", HTTP_POST, handle_pcf_save);
    server.on("/api/motor", HTTP_POST, web_config_handle_manual_motor);
    server.on("/api/motor/pullback-test", HTTP_POST, handle_pullback_test);
    server.on("/api/scan", HTTP_GET, handle_scan);
    server.on("/api/wifi", HTTP_POST, handle_wifi_save);
    server.on("/api/wifi/led", HTTP_POST, handle_wifi_led_save);
    server.on("/api/mdns", HTTP_POST, handle_mdns_save);
    server.on("/api/forget", HTTP_POST, handle_wifi_forget);
    server.on("/api/log", HTTP_GET, handle_log);
    server.on("/api/reboot", HTTP_GET, handle_reboot);
    server.on("/api/settings/reset", HTTP_POST, handle_config_reset);
    server.on("/api/factory", HTTP_POST, handle_factory_reset);
    ota_register_routes(server);
    server.onNotFound(handle_not_found);
}

// ------------------------------ http end ------------------------------

/**
 * 初始化 Web 管理服务
 * 初始化 WiFi 状态灯，读取 WiFi、HA 配置与网页项目名，启用 STA 双栈并异步联网，未配置 WiFi 时启动热点，按开关刷新灯效后启动 Web 与 HA 服务
 */
void web_config_init() {
    fans_revision = esp_random() & INT32_MAX;
    hal_wifi_led_init();
    load_wifi_settings();
    home_assistant_init();
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
#if CONFIG_LWIP_IPV6
    // 在首次连接前设置 STA 标志，配网和重连时由 Arduino 自动创建链路本地地址
    WiFi.enableIPv6(true);
#endif

    if (sta_ssid[0]) {
        start_sta_connect();
    } else {
        start_config_ap();
    }
    wifi_indicator_run();

    setup_routes();
    server.begin();
    websocket_init();
    home_assistant_start();
    LOG_MAIN("[web] HTTP 管理服务已启动");
}

/**
 * 轮询 Web 与 WiFi 状态
 * 处理 STA 重连并按配网、连接、重试和在线状态刷新指示灯，再轮询 mDNS、HTTP、强制门户 DNS 与 WebSocket
 */
void web_config_run() {
    if (sta_ssid[0]) {
        const uint32_t now = millis();
        if (WiFi.status() == WL_CONNECTED) {
            if (wifi_state != ST_IDLE || ap_mode) on_sta_connected();
        } else if (wifi_state == ST_CONNECTING) {
            if (static_cast<int32_t>(now - connect_deadline) >= 0) {
                LOG_MAIN("[web] 连接 WiFi 超时，开启或保留配网热点");
                if (!ap_mode) start_config_ap();
                schedule_sta_retry();
            }
        } else if (wifi_state == ST_RETRY_WAIT) {
            if (static_cast<int32_t>(now - retry_deadline) >= 0) start_sta_connect();
        } else if (!ap_mode) {
            LOG_MAIN("[web] WiFi 已断开，尝试重新连接");
            start_sta_connect();
        }
    }

    wifi_indicator_run();
    sync_mdns_name();
    server.handleClient();
    if (settings_restart_pending) {
        fan_control_stop_outputs();
        delay(300);
        ESP.restart();
    }
    websocket_run();
    if (ap_mode) dns.processNextRequest();
}

#endif
