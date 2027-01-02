#include "home_assistant.h"

#if defined(ARDUINO_ARCH_ESP32)

#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <mdns.h>
#include <mbedtls/x509_crt.h>
#include <time.h>
#include <ArduinoJson.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/semphr.h>
#include <new>
#include <memory>
#include <optional>
#include <utility>
#include <cstring>

#include "json_utils.h"
#include "log_bus.h"
#include "platform.h"
#include "settings_storage.h"
#include "BMCU.h"
#include "version.h"
#include "env_sensor.h"
#include "fan_control.h"
#include "str_utils.h"
#include "tls_heap.h"
#include "web_config.h"

// HA 配置独立存放，避免增加网络凭据时改变电机和接线记录格式
static constexpr uint32_t HA_RECORD_MAGIC_V2 = 0x48413032;
static constexpr uint32_t HA_RECORD_MAGIC_V3 = 0x48413033;
static constexpr uint32_t HA_RECORD_MAGIC_V4 = 0x48413034;
static constexpr uint32_t HA_RECORD_MAGIC = 0x48413035;
static constexpr uint8_t HA_SOURCE_POLL = 0;
static constexpr uint8_t HA_SOURCE_PUSH = 1;
static constexpr uint32_t HA_IDLE_POLL_MS = 10000;
static constexpr uint32_t HA_PRINTING_POLL_MS = 3000;
static constexpr uint32_t HA_IDLE_FRESH_MS = 30000;
static constexpr uint32_t HA_PRINTING_FRESH_MS = 12000;
static constexpr uint32_t HA_REQUEST_MS = 4000;
static constexpr uint32_t HA_FILAMENT_REQUEST_MS = 500;
static constexpr size_t HA_BODY_LIMIT = 8192;
static constexpr time_t HA_MIN_TIME = 1704067200; // 2024-01-01 UTC，排除上电后尚未校时的时钟
namespace {
    struct HaConfigV2 {
        char url[192] = {};
        char token[512] = {};
        char stage_entity[128] = {};
        char status_entity[128] = {};
        uint8_t enabled = 0;
        // HA04、HA05 依次使用旧格式的两个保留字节，原有字段偏移不变
        uint8_t source = HA_SOURCE_POLL;
        uint8_t controls_enabled = 0;
        uint8_t reserved = 0;
    };
    struct HaConfig : HaConfigV2 {
        char filament_entity[128] = {};
    };
    struct HaRecordV2 {
        uint32_t magic = HA_RECORD_MAGIC_V2;
        HaConfigV2 config;
        uint32_t checksum = 0;
    };
    struct HaRecord {
        uint32_t magic = HA_RECORD_MAGIC;
        HaConfigV2 config;
        char filament_entity[128] = {};
        uint32_t checksum = 0;
    };
    static_assert(sizeof(HaRecordV2) == 972 && sizeof(HaRecord) == 1100);
    enum class HaChange { Controls, Connection, Selection };
    enum class HaFilament : uint8_t { Unknown, Absent, Present };
    struct HaFilamentSample {
        uint32_t received = 0;
        HaFilament value = HaFilament::Unknown;
    };
    struct HaStatus {
        bool connected = false, sampled = false;
        uint32_t received = 0;
        HaFilamentSample filament;
        FanPrintState fan_print = FanPrintState::Unavailable;
        uint32_t fan_print_received = 0;
        char stage[96] = {}, print_status[40] = {};
        char error[160] = {};
    };

    struct HaEntityPage {
        uint32_t generation = 0, offset = 0, request = 0, completed = 0;
        bool requested = false, loading = false, ready = false, delivered = false;
        String body;
        char error[160] = {};
    };

    // HTTPClient 的正文循环可能在空读后继续等待，HTTP 和 HTTPS 都由底层客户端终止过期连接
    template<typename Transport>
    class HaClient : public Transport {
        uint32_t started = 0, request_ms = 0;
        /**
         * 检查本次请求的总期限，过期时关闭连接
         * @return 请求仍在期限内时返回 true
         */
        bool within_deadline() {
            if (millis() - started < request_ms) return true;
            Transport::stop();
            return false;
        }
    public:
        /**
         * 为本次 HA 请求重新计时，复用连接时也使用独立期限
         * @param timeout_ms 请求时限（毫秒）
         * @return 供 HTTPClient 借用的底层客户端
         */
        WiFiClient &start_request(const uint32_t timeout_ms) {
            started = millis();
            request_ms = timeout_ms;
            return *this;
        }
        /**
         * 查询请求期限内可读取的字节数
         * @return 连接过期时为 0，否则为网络缓冲字节数
         */
        int available() override { return within_deadline() ? Transport::available() : 0; }
        /**
         * 查询请求期限内的连接状态
         * @return 连接未过期且仍有效时返回非零值
         */
        uint8_t connected() override { return within_deadline() ? Transport::connected() : 0; }
        /**
         * 读取请求期限内的一个字节
         * @return 字节值，连接过期或没有数据时为 -1
         */
        int read() override { return within_deadline() ? Transport::read() : -1; }
        /**
         * 读取请求期限内的响应片段
         * @param buffer 输出缓冲
         * @param size 缓冲容量
         * @return 实际读取字节数，连接过期时为 -1
         */
        int read(uint8_t *buffer, size_t size) override {
            return within_deadline() ? Transport::read(buffer, size) : -1;
        }
        /**
         * 在请求期限内发送单个字节
         * @param value 待发送的字节
         * @return 成功写入的字节数
         */
        size_t write(uint8_t value) override { return write(&value, 1); }
        /**
         * 仅在请求期限内发送请求头和正文
         * @param buffer 待发送的数据
         * @param size 数据长度
         * @return 实际写入字节数，连接过期时为 0
         */
        size_t write(const uint8_t *buffer, size_t size) override {
            return within_deadline() ? Transport::write(buffer, size) : 0;
        }
    };

    /**
     * 检查 HA 服务端提供的证书链是否都在 UTC 有效期内
     * @param cert 服务端证书及其后续中间证书
     * @return 证书存在且时间全部有效时返回 true
     * Arduino 预编译的 mbedTLS 未启用 MBEDTLS_HAVE_TIME_DATE，需在握手后补查日期
     */
    bool ha_cert_dates_valid(const mbedtls_x509_crt *cert) {
        const time_t now = time(nullptr);
        tm utc{};
        if (!cert || now < HA_MIN_TIME || !gmtime_r(&now, &utc)) return false;
        const mbedtls_x509_time current{.year = utc.tm_year + 1900, .mon = utc.tm_mon + 1, .day = utc.tm_mday,
                                        .hour = utc.tm_hour, .min = utc.tm_min, .sec = utc.tm_sec};
        for (; cert; cert = cert->next) {
            if (mbedtls_x509_time_cmp(&current, &cert->valid_from) < 0 ||
                mbedtls_x509_time_cmp(&current, &cert->valid_to) > 0) return false;
        }
        return true;
    }

    class HaSecureClient final : public HaClient<WiFiClientSecure> {
    public:
        using WiFiClientSecure::connect;
        /**
         * 校验证书链、主机名和有效期，全部通过后才允许 HTTPClient 发送令牌
         * @param host HA 主机名
         * @param port HA 服务端口
         * @param timeout_ms TCP 连接超时（毫秒）
         * @return TLS 连接可用时返回 1，否则返回 0
         */
        int connect(const char *host, uint16_t port, int32_t timeout_ms) override {
            useBuiltinCACertBundle();
            setHandshakeTimeout(timeout_ms < 1000 ? 1 : 2);
            if (!WiFiClientSecure::connect(host, port, timeout_ms)) return 0;
            if (ha_cert_dates_valid(getPeerCertificate())) return 1;
            stop();
            return 0;
        }
    };

    // 只在同一轮、同一份配置内复用 TLS，轮询间隙释放内存；HTTPClient 必须先于底层客户端析构
    struct HaSession {
        const HaConfig &config;
        HaClient<WiFiClient> plain;
        std::optional<HaSecureClient> tls;
        HTTPClient http;
    };

    class HaBodyStream final : public Stream {
    public:
        String body;
        bool failed = false;
        /**
     * 将响应单字节写入有界缓冲
     * @param value 待追加字节
     * @return 成功追加的字节数
     */
        size_t write(uint8_t value) override { return write(&value, 1); }
        /**
     * 将 HTTP 响应片段写入有界缓冲
     * @param data 响应片段
     * @param size 片段长度
     * @return 成功追加的字节数，超限或内存不足时返回 0
     */
        size_t write(const uint8_t *data, size_t size) override {
            if (failed || size > HA_BODY_LIMIT - body.length() || !body.concat(reinterpret_cast<const char *>(data), size)) {
                failed = true;
                return 0;
            }
            return size;
        }
        /**
     * 查询只写缓冲可读取的字节数
     * @return 始终为 0
     */
        int available() override { return 0; }
        /**
     * 读取只写缓冲
     * @return 始终为 -1
     */
        int read() override { return -1; }
        /**
     * 查看只写缓冲的首字节
     * @return 始终为 -1
     */
        int peek() override { return -1; }
        /**
     * 完成内存写入，无需刷新外设
     */
        void flush() override {}
    };
}
static HaConfig ha_config;
static HaStatus ha_status;
static uint32_t ha_generation = 1;
static uint32_t ha_connection_generation = 1;
static portMUX_TYPE ha_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t ha_task = nullptr;
static bool ha_worker_stop = false;
static HaEntityPage ha_entity_page;
static SemaphoreHandle_t ha_entity_mutex = nullptr;

// 在 HA 侧只筛选打印机的阶段、打印状态和挤出机耗材传感器，ESP32 每次接收一个小页
static constexpr char HA_ENTITY_TEMPLATE[] = R"HA(
{%- set offset = offset | int(0) -%}
{%- set sensors = states.sensor | list -%}
{%- set print_sensors = sensors | selectattr('entity_id', 'match', '^sensor\\.[a-z0-9_]+_(current_stage|print_status)$') | selectattr('entity_id', 'match', '^sensor\\.[a-z0-9_]{1,120}$') | list -%}
{%- set filament_sensors = states.binary_sensor | selectattr('entity_id', 'match', '^binary_sensor\\.[a-z0-9_]+_extruder_filament$') | selectattr('entity_id', 'match', '^binary_sensor\\.[a-z0-9_]{1,113}$') | list -%}
{%- set candidates = (print_sensors + filament_sensors) | sort(attribute='entity_id') -%}
{%- set printers = sensors | selectattr('entity_id', 'search', '_printer_name$') | list -%}
{%- set related = namespace(entities=[]) -%}
{%- for entity in candidates -%}
    {%- set identity = entity.entity_id -%}
    {%- set filament = identity.startswith('binary_sensor.') -%}
    {%- set object_id = identity[14:] if filament else identity[7:] -%}
    {%- set printer = namespace(name='', prefix_length=0) -%}
    {%- for item in printers -%}
      {%- set prefix = item.entity_id[7:-13] -%}
      {%- if prefix and object_id.startswith(prefix ~ '_') and (prefix | length) > printer.prefix_length -%}
        {%- set printer.name = ((item.state if item.state not in ['unknown', 'unavailable', ''] else item.name | default(prefix, true)) | string)[:48] -%}
        {%- set printer.prefix_length = prefix | length -%}
      {%- endif -%}
    {%- endfor -%}
    {%- if printer.prefix_length or filament -%}
      {%- set kind = 'filament' if filament else 'stage' if object_id.endswith('_current_stage') else 'status' -%}
      {%- set related.entities = related.entities + [{'entity_id': identity, 'name': (entity.name | default(identity, true) | string)[:48], 'state': (entity.state | string)[:48], 'printer': printer.name, 'printer_id': object_id[:printer.prefix_length], 'kind': kind}] -%}
    {%- endif -%}
{%- endfor -%}
{%- set total = related.entities | length -%}
{%- set page = namespace(entities=[], full=false) -%}
{%- for row in related.entities[offset:offset + 16] -%}
  {%- if not page.full -%}
    {%- set trial_offset = offset + (page.entities | length) + 1 -%}
    {%- set trial = {'total': total, 'next_offset': trial_offset if trial_offset < total else none, 'entities': page.entities + [row]} -%}
    {%- set encoded = trial | to_json(ensure_ascii=False) -%}
    {%- if (encoded.encode('utf-8') | length) <= 7600 -%}
      {%- set page.entities = page.entities + [row] -%}
    {%- else -%}
      {%- set page.full = true -%}
    {%- endif -%}
  {%- endif -%}
{%- endfor -%}
{%- set next_offset = offset + (page.entities | length) -%}
{{- {'total': total, 'next_offset': next_offset if next_offset < total else none, 'entities': page.entities} | to_json(ensure_ascii=False) -}}
)HA";

/**
 * 检查 HA 实体 ID 的域及字符范围
 * @param entity 实体 ID
 * @param domain 包含结尾点号的实体域
 * @return 空串或有效实体 ID 时返回 true
 */
static bool ha_entity_valid(const char *entity, const char *domain) {
    if (!*entity) return true;
    const size_t prefix = strlen(domain);
    if (strncmp(entity, domain, prefix) != 0 || !entity[prefix]) return false;
    for (const char *p = entity + prefix; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) return false;
    return true;
}

/**
 * 判断 HA 地址是否要求 TLS 传输
 * @param url HA 服务地址
 * @return 地址以 https:// 开头时返回 true
 */
static bool ha_uses_tls(const char *url) {
    return strncmp(url, "https://", 8) == 0;
}

/**
 * 校验 HA 的 HTTP 或 HTTPS 地址
 * @param url 不带结尾斜杠的服务地址
 * @return 空串或主机、端口及可选路径前缀有效时返回 true
 * 两种协议均拒绝内嵌凭据、控制字符、查询串和片段
 */
static bool ha_url_valid(const char *url) {
    if (!*url) return true;
    const bool https = ha_uses_tls(url);
    if (!https && strncmp(url, "http://", 7) != 0) return false;
    const char *p = url + (https ? 8 : 7), *host = p;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
           (*p >= '0' && *p <= '9') || *p == '.' || *p == '-') ++p;
    if (p == host || *host == '.' || *host == '-' || p[-1] == '.' || p[-1] == '-') return false;
    if (*p == ':') {
        const char *start = ++p;
        uint32_t port = 0;
        while (*p >= '0' && *p <= '9') {
            port = port * 10u + static_cast<unsigned>(*p++ - '0');
            if (port > 65535u || p - start > 5) return false;
        }
        if (p == start || !port) return false;
    }
    if (*p && *p != '/') return false;
    for (; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || strchr("/._~-", *p))) return false;
    return true;
}

/**
 * 判断 HA 连接信息是否完整
 * @param config 已校验的配置
 * @return 地址和令牌均已填写时返回 true
 */
static bool ha_configured(const HaConfigV2 &config) {
    return config.url[0] && config.token[0];
}

/**
 * 判断配置是否使用 HA 推送作为状态来源
 * @param config 已校验的配置
 * @return 配置来源为推送到 BMCU 时返回 true
 */
static bool ha_source_is_push(const HaConfigV2 &config) {
    return config.source == HA_SOURCE_PUSH;
}

/**
 * 返回 HA 状态来源的接口名称
 * @param config 已校验的配置
 * @return 主动轮询返回 poll，HA 推送返回 push
 */
static const char *ha_source_name(const HaConfigV2 &config) {
    return ha_source_is_push(config) ? "push" : "poll";
}

/**
 * 判断是否允许局域网 HA 集成发现设备和操作通道，无需配置打印机状态读取
 * @return 已连接 WiFi 且已开启通道控制时返回 true
 */
static bool ha_controls_enabled() {
    return WiFi.status() == WL_CONNECTED && ha_config.controls_enabled;
}

// HA 集成的 mDNS 发现服务是否已发布
static bool ha_service_advertised = false;

/**
 * 按 HA 通道控制开关发布或撤回 mDNS 发现服务
 * 仅在状态变化且协议栈操作成功时更新已发布标记
 */
void home_assistant_sync_mdns() {
    const bool advertise = ha_controls_enabled();
    if (advertise == ha_service_advertised) return;
    const esp_err_t result = advertise ? mdns_service_add(nullptr, "_bmcu-esp", "_tcp", 80, nullptr, 0)
                                       : mdns_service_remove("_bmcu-esp", "_tcp");
    if (result == ESP_OK) ha_service_advertised = advertise;
}

/**
 * 清除 mDNS 已发布标记，供 mDNS 重启时重新发布
 */
void home_assistant_reset_mdns() {
    ha_service_advertised = false;
}

/**
 * 生成 HA 设备标识，避免地址重分配后把请求发给另一台 BMCU
 * @return 芯片唯一标识的十六进制文本
 */
static String ha_device_id() {
    char id[17];
    snprintf(id, sizeof(id), "%016llx", static_cast<unsigned long long>(hal_get_device_id()));
    return String(id);
}

/**
 * 判断是否已选择两个打印状态实体
 * @param config 已校验的配置
 * @return 当前阶段与打印状态均已选择时返回 true
 */
static bool ha_entities_selected(const HaConfig &config) {
    return config.stage_entity[0] && config.status_entity[0];
}

/**
 * 按记录版本校验 HA 配置，旧格式的保留字节必须为零
 * @param config 待检查的配置
 * @param magic 已识别的记录格式标识
 * @return 字段有效且启用打印机状态读取时连接信息完整则返回 true
 */
static bool ha_base_config_valid(const HaConfigV2 &config, const uint32_t magic = HA_RECORD_MAGIC) {
    if (!memchr(config.url, 0, sizeof(config.url)) || !memchr(config.token, 0, sizeof(config.token)) ||
        !memchr(config.stage_entity, 0, sizeof(config.stage_entity)) ||
        !memchr(config.status_entity, 0, sizeof(config.status_entity)) || config.enabled > 1 ||
        config.reserved || config.controls_enabled > (magic == HA_RECORD_MAGIC ? 1 : 0) ||
        config.source > (magic >= HA_RECORD_MAGIC_V4 ? HA_SOURCE_PUSH : HA_SOURCE_POLL)) return false;
    for (const char *p = config.token; *p; ++p)
        if (static_cast<uint8_t>(*p) < 33 || static_cast<uint8_t>(*p) > 126) return false;
    return ha_url_valid(config.url) && ha_entity_valid(config.stage_entity, "sensor.") &&
           ha_entity_valid(config.status_entity, "sensor.") &&
           (!config.enabled || ha_configured(config));
}

/**
 * 检查可选的挤出机耗材实体
 * @param entity 固定长度的实体 ID 字段
 * @return 已终止的空串或合法二元传感器 ID 时返回 true
 */
static bool ha_filament_entity_valid(const char (&entity)[128]) {
    return memchr(entity, 0, sizeof(entity)) && ha_entity_valid(entity, "binary_sensor.");
}

/**
 * 计算 HA 记录格式标识与配置的 CRC32
 * @param record 待检查的记录
 * @param length 从格式标识到 checksum 字段之前的字节数
 * @return 不包含 checksum 字段的 CRC32
 */
static uint32_t ha_record_crc(const void *record, const size_t length) {
    uint32_t crc = 0xFFFFFFFFu;
    const auto *bytes = static_cast<const uint8_t *>(record);
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/**
 * 检查 HA 存储记录的格式、配置及 CRC
 * @param record 已按当前长度读取的记录
 * @return HA03 至 HA05 记录完整且符合对应格式时返回 true
 */
static bool ha_record_valid(const HaRecord &record) {
    return (record.magic == HA_RECORD_MAGIC_V3 || record.magic == HA_RECORD_MAGIC_V4 || record.magic == HA_RECORD_MAGIC) &&
           ha_base_config_valid(record.config, record.magic) &&
           ha_filament_entity_valid(record.filament_entity) &&
           record.checksum == ha_record_crc(&record, offsetof(HaRecord, checksum));
}

/**
 * 加载独立 HA 配置
 * HA02 至 HA04 按原格式验证后在内存中沿用原开关控制通道，缺失、损坏或未知格式不写回
 */
static void ha_load_config() {
    ha_connection_generation = esp_random();
    if (!ha_connection_generation) ha_connection_generation = 1;
    Preferences prefs;
    if (!prefs.begin("home_assistant", true)) return;
    const size_t length = prefs.getBytesLength("config");
    if (length == sizeof(HaRecord)) {
        HaRecord record;
        if (prefs.getBytes("config", &record, sizeof(record)) == sizeof(record) && ha_record_valid(record)) {
            static_cast<HaConfigV2 &>(ha_config) = record.config;
            if (record.magic != HA_RECORD_MAGIC) ha_config.controls_enabled = ha_config.enabled;
            memcpy(ha_config.filament_entity, record.filament_entity, sizeof(record.filament_entity));
        }
    } else if (length == sizeof(HaRecordV2)) {
        HaRecordV2 record;
        if (prefs.getBytes("config", &record, sizeof(record)) == sizeof(record) && record.magic == HA_RECORD_MAGIC_V2 &&
            ha_base_config_valid(record.config, record.magic) &&
            record.checksum == ha_record_crc(&record, offsetof(HaRecordV2, checksum))) {
            static_cast<HaConfigV2 &>(ha_config) = record.config;
            ha_config.controls_enabled = ha_config.enabled;
            memset(ha_config.filament_entity, 0, sizeof(ha_config.filament_entity));
        }
    }
    prefs.end();
}

/**
 * 核对 NVS 回读数据与预期记录逐字节一致
 * @param prefs 已打开的 HA 命名空间
 * @param expected 候选记录或原始备份
 * @param buffer 容量至少为 length 的临时缓冲
 * @param length 预期记录的完整长度
 * @return 长度和完整字节一致时返回 true
 */
static bool ha_record_matches(Preferences &prefs, const void *expected, void *buffer, const size_t length) {
    return prefs.getBytesLength("config") == length && prefs.getBytes("config", buffer, length) == length &&
           !memcmp(expected, buffer, length);
}

/**
 * 保存 HA 候选记录并回读验证
 * @param config 已校验的新配置
 * @return 写入及回读一致时返回 true；失败时恢复原始记录字节或删除新增键，并保持运行配置不变
 */
static bool ha_save_config(const HaConfig &config) {
    HaRecord candidate;
    candidate.config = config;
    memcpy(candidate.filament_entity, config.filament_entity, sizeof(candidate.filament_entity));
    candidate.checksum = ha_record_crc(&candidate, offsetof(HaRecord, checksum));
    if (!ha_record_valid(candidate)) return false;
    Preferences prefs;
    if (!prefs.begin("home_assistant", false)) return false;
    const size_t previous_size = prefs.getBytesLength("config");
    const std::unique_ptr<uint8_t[]> previous(previous_size ? new (std::nothrow) uint8_t[previous_size] : nullptr);
    const std::unique_ptr<uint8_t[]> verified(new (std::nothrow) uint8_t[previous_size > sizeof(candidate) ? previous_size : sizeof(candidate)]);
    if (!verified || (previous_size ? !previous || prefs.getBytes("config", previous.get(), previous_size) != previous_size
                                   : prefs.isKey("config"))) {
        prefs.end();
        return false;
    }
    const bool saved = prefs.putBytes("config", &candidate, sizeof(candidate)) == sizeof(candidate) &&
                       ha_record_matches(prefs, &candidate, verified.get(), sizeof(candidate));
    if (!saved) {
        const bool restored = previous_size ?
            (ha_record_matches(prefs, previous.get(), verified.get(), previous_size) ||
             (prefs.putBytes("config", previous.get(), previous_size) == previous_size &&
              ha_record_matches(prefs, previous.get(), verified.get(), previous_size))) :
            (!prefs.isKey("config") || (prefs.remove("config") && !prefs.isKey("config")));
        LOG_MAIN("[ha] 配置保存或回读失败，原记录回滚%s", restored ? "成功" : "失败，需重新保存");
    }
    prefs.end();
    return saved;
}

/**
 * 在独立任务发起一次有界的 HA HTTP 或 HTTPS 请求
 * @param session 本轮配置及网络连接
 * @param path API 路径
 * @param payload 非空时直接用调用方的 JSON 缓冲发送 POST，否则发送 GET
 * @param body 输出响应正文
 * @param error 输出不包含令牌和响应正文的错误信息
 * @param request_ms 请求总时限（毫秒），可选状态使用更短的时限
 * @return HTTP 状态码；传输或正文读取失败时返回负数
 * 禁止跟随重定向或降级到明文；只复用同一轮中已完整读取响应的 HTTPS 连接
 * 连接及空闲读写限时，客户端总期限终止迟迟不结束的正文
 */
static int ha_http(HaSession &session, const String &path, char *payload, String &body, String &error,
                   const uint32_t request_ms = HA_REQUEST_MS) {
    const auto &config = session.config;
    auto &http = session.http;
    http.end(); // 清除上次请求头，已读完的 keep-alive 连接仍可使用
    if (ha_uses_tls(config.url)) {
        if (time(nullptr) < HA_MIN_TIME) {
            error = "HA HTTPS 等待校时，请检查 NTP 网络连接后刷新";
            return -1;
        }
        if (!http.connected() && !TlsHeap{}.ready()) {
            error = "内存不足，无法连接 HA HTTPS";
            return -1;
        }
        if (!session.tls) session.tls.emplace();
    }
    WiFiClient &client = session.tls ? session.tls->start_request(request_ms) : session.plain.start_request(request_ms);
    const uint16_t socket_ms = request_ms < 1500u ? request_ms : 1500u;
    http.setConnectTimeout(socket_ms);
    http.setTimeout(socket_ms);
    http.setReuse(session.tls && !payload);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (!http.begin(client, String(config.url) + path)) {
        client.stop();
        error = "无法创建 HA 请求";
        return -1;
    }
    http.addHeader("Authorization", String("Bearer ") + config.token);
    http.addHeader("Accept", "application/json");
    if (payload) http.addHeader("Content-Type", "application/json");
    const int code = payload ? http.POST(reinterpret_cast<uint8_t *>(payload), strlen(payload)) : http.GET();
    if (code < 200 || code >= 300) {
        client.stop();
        error = code <= 0 && session.tls ? "HA HTTPS 连接失败，请检查网络、域名和证书有效性" :
                code <= 0 ? "HA 连接失败或请求超时" :
                code == 401 ? "HA 令牌无效或已过期（401）" :
                code == 403 ? "HA 拒绝访问，请检查权限（403）" :
                code == 404 ? "HA 实体或接口不存在（404）" :
                code >= 300 && code < 400 ? "HA 地址发生重定向，请填写最终的 HTTP 或 HTTPS 地址" :
                String("HA 请求失败（HTTP ") + String(code) + "）";
        return code;
    }
    HaBodyStream sink;
    if (http.getSize() > static_cast<int>(HA_BODY_LIMIT) || http.writeToStream(&sink) < 0 || sink.failed) {
        client.stop();
        error = "HA 响应过大或读取不完整";
        return -1;
    }
    body = std::move(sink.body);
    return code;
}

/**
 * 读取并严格解析一个 HA 实体状态
 * @param session 本轮配置及网络连接
 * @param entity 要读取的实体 ID
 * @param state 输出原始状态
 * @param capacity 状态缓冲容量
 * @param error 输出错误原因
 * @param request_ms 请求总时限（毫秒）
 * @return HTTP、JSON、实体 ID 和状态字符串全部有效时返回 true
 */
static bool ha_read_entity(HaSession &session, const char *entity, char *state, const size_t capacity, String &error,
                           const uint32_t request_ms = HA_REQUEST_MS) {
    String body;
    const int code = ha_http(session, String("/api/states/") + entity, nullptr, body, error, request_ms);
    if (code < 200 || code >= 300) return false;
    JsonDocument json;
    String id, value;
    bool valid = Json::parse(json, body.c_str(), body.length()) &&
                 Json::string(json, "entity_id", id) && id == entity &&
                 Json::string(json, "state", value) && value.length() > 0 && value.length() < capacity;
    if (valid) {
        for (unsigned int i = 0; i < value.length(); ++i) {
            if (const char p = value[i]; static_cast<uint8_t>(p) < 32) valid = false;
        }
    }
    if (valid) copy_str(state, capacity, value.c_str());
    else error = "HA 实体响应缺少有效状态";
    return valid;
}

/**
 * 判断 HA 当前阶段和打印状态是否均确认打印中
 * @param stage 当前阶段
 * @param print_status 打印状态
 * @return 阶段为 printing 且打印状态为 running 时返回 true
 */
static bool ha_printing_state(const char *stage, const char *print_status) {
    return stage && print_status && !strcmp(stage, "printing") && !strcmp(print_status, "running");
}

/**
 * 获取当前 HA 状态对应的过期时限
 * @param stage 当前阶段
 * @param print_status 打印状态
 * @return 打印中返回打印中过期时限，其他状态返回空闲时限
 */
static uint32_t ha_fresh_ms(const char *stage, const char *print_status) {
    return ha_printing_state(stage, print_status) ? HA_PRINTING_FRESH_MS : HA_IDLE_FRESH_MS;
}

/**
 * 提交当前代次的实体快照
 * @param generation 请求使用的配置代次
 * @param status 新的实体快照
 * @return 配置仍一致且快照已发布时返回 true
 * 旧配置的网络读取不能覆盖当前配置的快照
 */
static bool ha_publish_status(const uint32_t generation, const HaStatus &status) {
    portENTER_CRITICAL(&ha_lock);
    const bool current = generation == ha_generation;
    if (current) ha_status = status;
    portEXIT_CRITICAL(&ha_lock);
    return current;
}

/**
 * 转换 HA 打印状态为风扇规则使用的任务状态
 * @param state 打印状态实体的状态文本
 * @return 打印中、暂停、完成、空闲或不可用
 */
static FanPrintState ha_fan_print_state(const char *state) {
    if (!strcmp(state, "running")) return FanPrintState::Running;
    if (!strcmp(state, "pause")) return FanPrintState::Paused;
    if (!strcmp(state, "finish")) return FanPrintState::Finished;
    if (!strcmp(state, "idle") || !strcmp(state, "failed") || !strcmp(state, "prepare") ||
        !strcmp(state, "init") || !strcmp(state, "slicing")) return FanPrintState::Idle;
    return FanPrintState::Unavailable;
}

/**
 * 在同一轮 HA 会话中读取当前阶段、打印状态和可选挤出机耗材状态
 * @param session 本轮配置及网络连接
 * @param generation 配置代次
 * @param status 输出实体快照
 * @return 当前阶段和打印状态读取成功且配置代次未改变时返回 true
 * 耗材实体可选，读取失败只影响耗材显示，不影响两项打印状态
 */
static bool ha_poll(HaSession &session, const uint32_t generation, HaStatus &status) {
    const auto &config = session.config;
    String error;
    status = HaStatus();
    const bool stage_valid = ha_read_entity(session, config.stage_entity, status.stage, sizeof(status.stage), error);
    String print_error;
    const uint32_t print_started = millis();
    const bool print_valid = ha_read_entity(session, config.status_entity, status.print_status,
                                           sizeof(status.print_status), print_error);
    if (print_valid) {
        status.fan_print = ha_fan_print_state(status.print_status);
        status.fan_print_received = print_started;
    }
    const bool valid = stage_valid && print_valid;
    if (valid) {
        if (config.filament_entity[0]) {
            status.filament.received = millis();
            String filament_error;
            char state[16] = {};
            if (ha_read_entity(session, config.filament_entity, state, sizeof(state), filament_error,
                               HA_FILAMENT_REQUEST_MS)) {
                if (!strcmp(state, "on")) status.filament.value = HaFilament::Present;
                else if (!strcmp(state, "off")) status.filament.value = HaFilament::Absent;
            }
        }
        status.connected = status.sampled = true;
        status.received = millis();
    } else {
        status.stage[0] = status.print_status[0] = 0;
        copy_str(status.error, sizeof(status.error), (stage_valid ? print_error : error).c_str());
    }
    return ha_publish_status(generation, status) && valid;
}

/**
 * 校验 HA 实体分页响应的范围、推进方向和候选字段
 * @param body HA 模板返回的 JSON
 * @param offset 本轮请求的偏移
 * @return 小页结构完整、实体类型正确且游标可以前进时返回 true
 */
static bool ha_entity_page_valid(const String &body, const uint32_t offset) {
    JsonDocument json;
    if (!Json::parse(json, body.c_str(), body.length())) return false;
    const JsonVariantConst entities = json["entities"];
    const bool is_array = entities.is<JsonArrayConst>();
    const uint32_t count = is_array ? static_cast<uint32_t>(entities.as<JsonArrayConst>().size()) : 0u;
    uint32_t total_count = 0;
    bool valid = Json::uint(json, "total", total_count, 100000) && is_array && count <= 16;
    if (valid) {
        const uint32_t end = offset + count;
        valid = count ? end <= total_count : offset >= total_count;
        if (json["next_offset"].isNull()) valid = valid && end >= total_count;
        else {
            uint32_t next_offset = 0;
            valid = valid && count > 0 && Json::uint(json, "next_offset", next_offset, total_count) &&
                    next_offset == end && next_offset < total_count;
        }
    }
    if (valid) {
        for (const JsonVariantConst row : entities.as<JsonArrayConst>()) {
            String id, kind;
            if (!Json::string(row, "entity_id", id) || id.isEmpty() || id.length() >= 128 ||
                !Json::string(row, "kind", kind)) { valid = false; break; }
            const bool filament = kind == "filament";
            if ((!filament && kind != "stage" && kind != "status") ||
                !ha_entity_valid(id.c_str(), filament ? "binary_sensor." : "sensor.")) {
                valid = false;
                break;
            }
            for (const char *fields[] = {"name", "state", "printer", "printer_id"}; const char *field : fields) {
                if (String value; !Json::string(row, field, value) || value.length() > 192) valid = false;
            }
        }
    }
    return valid;
}

/**
 * 请求实体列表的一页，只更新后台任务队列
 * @param generation 当前连接代次
 * @param offset 候选偏移
 * @param refresh 是否重新读取同一页
 * @return 队列和缓存可以访问时返回 true
 * 锁内不进行网络操作，新连接和显式刷新作废旧响应；普通请求等待在途页完成并被取走
 * 已完成页最多保留五秒等待原客户端，避免关闭网页后阻挡其他客户端
 */
static bool ha_queue_entity_page(const uint32_t generation,const  uint32_t offset,const  bool refresh) {
    if (!ha_entity_mutex || xSemaphoreTake(ha_entity_mutex, 0) != pdTRUE) return false;
    const bool serving_other = !refresh && ha_entity_page.generation == generation && ha_entity_page.offset != offset &&
        (ha_entity_page.loading || (!ha_entity_page.delivered && (ha_entity_page.ready || ha_entity_page.error[0]) &&
                                   millis() - ha_entity_page.completed < 5000u));
    if (!serving_other && (refresh || ha_entity_page.generation != generation || ha_entity_page.offset != offset ||
        (!ha_entity_page.ready && !ha_entity_page.loading && !ha_entity_page.error[0]))) {
        const uint32_t request = ha_entity_page.request + 1u;
        ha_entity_page = HaEntityPage();
        ha_entity_page.generation = generation;
        ha_entity_page.offset = offset;
        ha_entity_page.request = request;
        ha_entity_page.requested = ha_entity_page.loading = true;
    }
    xSemaphoreGive(ha_entity_mutex);
    return true;
}

/**
 * 在后台通过独立的 HTTP 或 HTTPS 会话执行一次已排队的实体发现请求
 * @param config 本轮连接配置
 * @param generation 运行配置代次
 * @param connection_generation 连接代次
 * 编码完成后先释放模板解析树再握手；分页正文只在互斥锁内交换，不持锁等待网络
 * 旧连接和旧页请求均不能覆盖新缓存
 */
static void ha_discover_entities(const HaConfig &config, const uint32_t generation, const uint32_t connection_generation) {
    if (!ha_entity_mutex || xSemaphoreTake(ha_entity_mutex, 0) != pdTRUE) return;
    const bool requested = ha_entity_page.requested && ha_entity_page.generation == connection_generation;
    const uint32_t offset = ha_entity_page.offset, request = ha_entity_page.request;
    if (requested) ha_entity_page.requested = false;
    xSemaphoreGive(ha_entity_mutex);
    if (!requested) return;

    String body, error;
    bool valid = false;
    if (WiFi.status() != WL_CONNECTED) error = "WiFi 未连接，请恢复后刷新实体列表";
    else {
        String encoded;
        bool built = false;
        {
            JsonDocument payload;
            payload["template"] = HA_ENTITY_TEMPLATE;
            payload["variables"]["offset"] = offset;
            built = Json::write(payload, encoded);
        }
        if (!built) error = "内存不足，无法准备实体查询";
        else {
            HaSession session{config};
            const int code = ha_http(session, "/api/template", encoded.begin(), body, error);
            if (code >= 200 && code < 300) {
                valid = ha_entity_page_valid(body, offset);
                if (!valid) error = "HA 实体列表格式不完整，请刷新重试";
            } else if (code == 403) error = "发现实体需要 HA 管理员的长期访问令牌（403）";
        }
    }
    bool published = false;
    if (xSemaphoreTake(ha_entity_mutex, portMAX_DELAY) == pdTRUE) {
        if (ha_entity_page.generation == connection_generation && ha_entity_page.request == request) {
            ha_entity_page.loading = false;
            ha_entity_page.ready = valid;
            ha_entity_page.completed = millis();
            ha_entity_page.body = valid ? std::move(body) : String();
            copy_str(ha_entity_page.error, sizeof(ha_entity_page.error), error.c_str());
            published = true;
        }
        xSemaphoreGive(ha_entity_mutex);
    }
    // 已选实体的状态由轮询更新，列表发现失败不能遮盖正常的打印状态
    if (published) {
        portENTER_CRITICAL(&ha_lock);
        if (generation == ha_generation && !ha_entities_selected(ha_config)) {
            ha_status.connected = valid;
            copy_str(ha_status.error, sizeof(ha_status.error), error.c_str());
        }
        portEXIT_CRITICAL(&ha_lock);
    }
}

/**
 * 按需创建实体列表互斥锁
 * @return 互斥锁可用时返回 true
 */
static bool ha_ensure_entity_mutex() {
    if (ha_entity_mutex) return true;
    ha_entity_mutex = xSemaphoreCreateMutex();
    return ha_entity_mutex != nullptr;
}

/**
 * 判断实体列表是否还有等待处理的发现请求
 * @return 有未完成请求或刚完成等待取走的页面时返回 true
 * 网络锁被其他任务占用时保持任务继续运行，避免误退出
 */
static bool ha_discovery_pending() {
    if (!ha_entity_mutex) return false;
    uint32_t connection_generation;
    portENTER_CRITICAL(&ha_lock);
    connection_generation = ha_connection_generation;
    portEXIT_CRITICAL(&ha_lock);
    if (xSemaphoreTake(ha_entity_mutex, pdMS_TO_TICKS(10)) != pdTRUE) return true;
    const bool pending = ha_entity_page.generation == connection_generation &&
                         (ha_entity_page.requested || ha_entity_page.loading ||
                         (!ha_entity_page.delivered && (ha_entity_page.ready || ha_entity_page.error[0]) &&
                          millis() - ha_entity_page.completed < 5000u));
    xSemaphoreGive(ha_entity_mutex);
    return pending;
}

/**
 * 释放实体列表缓存，避免页面未取走时长期占用响应缓冲
 */
static void ha_release_entity_page() {
    if (!ha_entity_mutex || xSemaphoreTake(ha_entity_mutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
    if (!ha_entity_page.loading) {
        ha_entity_page.ready = false;
        ha_entity_page.body = String();
    }
    xSemaphoreGive(ha_entity_mutex);
}

/**
 * 判断 HA 后台任务是否仍有工作需要执行
 * @return HA 已启用且处于主动轮询模式并已选择实体，或存在待处理实体发现请求时返回 true
 */
static bool ha_worker_wanted() {
    HaConfig config;
    portENTER_CRITICAL(&ha_lock);
    config = ha_config;
    portEXIT_CRITICAL(&ha_lock);
    if (!config.enabled || !ha_configured(config)) return false;
    if (!ha_source_is_push(config) && ha_entities_selected(config)) return true;
    return ha_discovery_pending();
}

/**
 * 在后台按需读取 HA 状态或处理实体列表发现请求
 * @param arg 未使用的任务参数
 * HA 主动轮询未打印时每 10 秒、打印中每 3 秒读取三个状态；停用时不保留任务，推送模式只在实体发现期间临时运行
 */
static void ha_worker(void *arg) {
    (void)arg;
    uint32_t seen_generation = 0, next_poll = 0, poll_ms = HA_IDLE_POLL_MS;
    uint32_t ntp_started = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        bool stop;
        portENTER_CRITICAL(&ha_lock);
        stop = ha_worker_stop;
        portEXIT_CRITICAL(&ha_lock);
        if (stop || !ha_worker_wanted()) {
            ha_release_entity_page();
            portENTER_CRITICAL(&ha_lock);
            ha_task = nullptr;
            ha_worker_stop = false;
            portEXIT_CRITICAL(&ha_lock);
            vTaskDelete(nullptr);
            return;
        }
        HaConfig config;
        portENTER_CRITICAL(&ha_lock);
        config = ha_config;
        const uint32_t generation = ha_generation;
        const uint32_t connection_generation = ha_connection_generation;
        portEXIT_CRITICAL(&ha_lock);
        if (seen_generation != generation) {
            seen_generation = generation;
            next_poll = 0;
            poll_ms = HA_IDLE_POLL_MS;
        }
        if (!ha_configured(config)) continue;
        if (ha_uses_tls(config.url) && WiFi.status() == WL_CONNECTED) {
            if (!ntp_started) {
                configTime(0, 0, "ntp.aliyun.com", "pool.ntp.org");
                ntp_started = millis();
            }
            // 首次校时期间保留待处理的实体请求；超时后由 ha_http 报错，不降级到明文
            if (time(nullptr) < HA_MIN_TIME && millis() - ntp_started < 10000u) continue;
        }
        ha_discover_entities(config, generation, connection_generation);
        portENTER_CRITICAL(&ha_lock);
        const bool changed = generation != ha_generation;
        portEXIT_CRITICAL(&ha_lock);
        if (changed || !config.enabled || ha_source_is_push(config) || !ha_entities_selected(config)) continue;
        if (WiFi.status() != WL_CONNECTED) {
            next_poll = 0;
            HaStatus offline;
            copy_str(offline.error, sizeof(offline.error), "WiFi 未连接，等待恢复");
            ha_publish_status(generation, offline);
            continue;
        }
        if (next_poll && static_cast<int32_t>(millis() - next_poll) < 0) continue;
        HaSession session{config};
        HaStatus status;
        const bool valid = ha_poll(session, generation, status);
        if (valid) poll_ms = ha_printing_state(status.stage, status.print_status) ? HA_PRINTING_POLL_MS : HA_IDLE_POLL_MS;
        next_poll = millis() + poll_ms;
    }
}

/**
 * 按需启动 HA 后台网络任务
 * 只有 HA 启用且存在主动轮询或实体发现工作才创建任务，停用或推送模式下不保留常驻任务
 */
static void ha_start_worker() {
    if (ha_task) return;
    HaConfig config;
    portENTER_CRITICAL(&ha_lock);
    config = ha_config;
    portEXIT_CRITICAL(&ha_lock);
    if (!config.enabled || !ha_configured(config)) return;
    if (!ha_ensure_entity_mutex()) {
        copy_str(ha_status.error, sizeof(ha_status.error), "内存不足，无法准备实体列表，请稍后重新保存");
        return;
    }
    if (!ha_worker_wanted()) return;
    portENTER_CRITICAL(&ha_lock);
    ha_worker_stop = false;
    portEXIT_CRITICAL(&ha_lock);
    if (xTaskCreate(ha_worker, "ha_network", 12u * 1024u, nullptr, 1, &ha_task) != pdPASS) {
        ha_task = nullptr;
        portENTER_CRITICAL(&ha_lock);
        copy_str(ha_status.error, sizeof(ha_status.error), "内存不足，无法启动 HA 读取，请稍后重新保存");
        portEXIT_CRITICAL(&ha_lock);
    }
}

/**
 * 根据当前配置和实体发现状态同步 HA 后台任务
 * 无工作需要时请求任务退出，释放常驻任务栈
 */
static void ha_sync_worker() {
    if (ha_worker_wanted()) {
        portENTER_CRITICAL(&ha_lock);
        ha_worker_stop = false;
        portEXIT_CRITICAL(&ha_lock);
        ha_start_worker();
    } else {
        portENTER_CRITICAL(&ha_lock);
        ha_worker_stop = true;
        portEXIT_CRITICAL(&ha_lock);
    }
}

/**
 * 分别返回 HA 通道控制和打印机状态读取配置，隐藏已保存令牌
 * @param server Web 服务对象
 * 令牌只返回是否已设置，禁止回显到网页、状态或日志
 */
static void handle_ha_get(WebServer &server) {
    JsonDocument doc;
    doc["id"] = ha_device_id();
    doc["controls_enabled"] = ha_config.controls_enabled != 0;
    doc["enabled"] = ha_config.enabled != 0;
    doc["configured"] = ha_configured(ha_config);
    doc["selected"] = ha_entities_selected(ha_config);
    doc["generation"] = ha_connection_generation;
    doc["source"] = ha_source_name(ha_config);
    doc["url"] = ha_config.url;
    doc["stage_entity"] = ha_config.stage_entity;
    doc["status_entity"] = ha_config.status_entity;
    doc["filament_entity"] = ha_config.filament_entity;
    doc["token_set"] = ha_config.token[0] != 0;
    String json;
    Json::write(doc, json);
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", json);
}

/**
 * 拒绝 HA 表单中的未知字段和重复字段
 * @param server Web 服务对象
 * @param keys 允许的字段名数组
 * @param count 字段数量
 * @return 所有提交字段均已识别且未重复时返回 true
 */
static bool ha_fields_valid(WebServer &server, const char *const *keys, const size_t count) {
    for (int i = 0; i < server.args(); ++i) {
        const String key = server.argName(i);
        bool known = false;
        for (size_t k = 0; k < count; ++k) known |= key == keys[k];
        for (int other = 0; other < i; ++other) if (server.argName(other) == key) return false;
        if (!known) return false;
    }
    return true;
}

/**
 * 严格解析 HA 请求中的无符号整数
 * @param server Web 服务对象
 * @param key 请求参数名
 * @param value 输出整数
 * @return 参数存在、无多余字符且未溢出时返回 true
 */
static bool ha_argument_uint(WebServer &server, const char *key, uint32_t &value) {
    if (!server.hasArg(key)) return false;
    const String text = server.arg(key);
    if (text.isEmpty()) return false;
    uint32_t result = 0;
    for (size_t i = 0; i < text.length(); ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        const uint32_t digit = text[i] - '0';
        if (result > (UINT32_MAX - digit) / 10u) return false;
        result = result * 10u + digit;
    }
    value = result;
    return true;
}

/**
 * 检查 HA 推送的状态文本长度和控制字符
 * @param value 状态文本
 * @param capacity 目标缓冲区容量
 * @return 允许为空且不超出目标容量、不含控制字符时返回 true
 */
static bool ha_push_text_allowed(const String &value, const size_t capacity) {
    if (value.length() >= capacity) return false;
    for (size_t i = 0; i < value.length(); ++i)
        if (static_cast<uint8_t>(value[i]) < 32) return false;
    return true;
}

/**
 * 接收 HA 集成推送的当前阶段、打印状态和可选挤出机耗材状态
 * @param server Web 服务对象
 * 仅在 HA 启用且状态来源为推送时接受，校验设备 ID、字段名和状态范围
 */
static void handle_ha_state(WebServer &server) {
    const char *keys[] = {"id", "stage", "print_status", "filament"};
    const bool fields_ok = ha_fields_valid(server, keys, 4);
    if (!ha_config.enabled || !ha_configured(ha_config) || !ha_source_is_push(ha_config)) {
        server.send(403, "application/json", "{\"ok\":false,\"msg\":\"未启用 HA 状态推送\"}");
        return;
    }
    const bool has_states = server.hasArg("stage") && server.hasArg("print_status");
    if (!fields_ok || !server.hasArg("id") || !has_states) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"HA 推送字段不完整\"}");
        return;
    }
    const String id = server.arg("id");
    if (id.length() != 16 || id != ha_device_id()) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"HA 推送设备标识不匹配\"}");
        return;
    }
    const String stage = server.arg("stage"), print_status = server.arg("print_status");
    const bool has_filament = server.hasArg("filament");
    const String filament = has_filament ? server.arg("filament") : String();
    if (!ha_push_text_allowed(stage, sizeof(HaStatus::stage)) ||
        !ha_push_text_allowed(print_status, sizeof(HaStatus::print_status)) ||
        (has_filament && !filament.isEmpty() && filament != "on" && filament != "off")) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"HA 推送状态格式无效\"}");
        return;
    }

    HaStatus status;
    if (!stage.isEmpty() && !print_status.isEmpty()) {
        status.connected = status.sampled = true;
        status.received = millis();
        copy_str(status.stage, sizeof(status.stage), stage.c_str());
        copy_str(status.print_status, sizeof(status.print_status), print_status.c_str());
        status.fan_print = ha_fan_print_state(status.print_status);
        status.fan_print_received = status.received;
        status.filament.received = status.received;
        if (filament == "on") status.filament.value = HaFilament::Present;
        else if (filament == "off") status.filament.value = HaFilament::Absent;
    } else {
        copy_str(status.error, sizeof(status.error), "HA 推送状态不可用");
    }
    uint32_t generation;
    portENTER_CRITICAL(&ha_lock);
    generation = ha_generation;
    portEXIT_CRITICAL(&ha_lock);
    ha_publish_status(generation, status);
    server.send(200, "application/json", "{\"ok\":true}");
}

/**
 * 持久化并应用 HA 候选配置
 * @param server Web 服务对象
 * @param candidate 已完成范围校验的配置
 * @param change 保存的配置类别，切换通道控制时保留打印状态、连接代次及后台任务
 * @return 保存及回读成功时返回 true，失败时已回复错误并保留原配置
 */
static bool ha_apply_config(WebServer &server, const HaConfig &candidate, const HaChange change) {
    const bool changed = memcmp(static_cast<const HaConfigV2 *>(&candidate), static_cast<const HaConfigV2 *>(&ha_config),
                                sizeof(HaConfigV2)) || strcmp(candidate.filament_entity, ha_config.filament_entity);
    if (changed && !ha_save_config(candidate)) {
        server.send(500, "application/json", "{\"ok\":false,\"msg\":\"HA 保存或回读失败，原配置仍生效，请重试\"}");
        return false;
    }
    portENTER_CRITICAL(&ha_lock);
    ha_config = candidate;
    if (change == HaChange::Controls) {
        portEXIT_CRITICAL(&ha_lock);
        return true;
    }
    if (++ha_generation == 0) ++ha_generation;
    if (change == HaChange::Connection && ++ha_connection_generation == 0) ++ha_connection_generation;
    ha_status = HaStatus();
    portEXIT_CRITICAL(&ha_lock);
    ha_sync_worker();
    return true;
}

/**
 * 单独保存局域网 HA 通道控制开关，不要求 HA 地址、令牌或打印机实体
 * @param server Web 服务对象
 */
static void handle_ha_controls(WebServer &server) {
    const String enabled = server.arg("enabled");
    if (server.args() != 1 || (enabled != "0" && enabled != "1")) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"HA 通道控制开关无效\"}");
        return;
    }
    HaConfig candidate = ha_config;
    candidate.controls_enabled = enabled == "1";
    if (ha_apply_config(server, candidate, HaChange::Controls))
        server.send(200, "application/json", "{\"ok\":true}");
}

/**
 * 保存打印机状态读取配置，启用时排队验证连接并加载首个实体页
 * @param server Web 服务对象
 * 地址和令牌可先独立保存，空令牌保留原值；更换地址时清除旧实体选择，避免关联到另一台设备
 */
static void handle_ha_save(WebServer &server) {
    const char *keys[] = {"enabled", "url", "token", "source"};
    bool valid = ha_fields_valid(server, keys, 4) && server.hasArg("url") &&
                 (!server.hasArg("enabled") || server.arg("enabled") == "0" || server.arg("enabled") == "1");
    HaConfig candidate = ha_config;
    String url = server.arg("url"), token = server.arg("token");
    url.trim();
    while (url.endsWith("/")) url.remove(url.length() - 1);
    valid &= url.length() < sizeof(candidate.url) && token.length() < sizeof(candidate.token) &&
             url.length() == strlen(url.c_str()) && token.length() == strlen(token.c_str());
    if (valid) {
        if (url != candidate.url) {
            memset(candidate.stage_entity, 0, sizeof(candidate.stage_entity));
            memset(candidate.status_entity, 0, sizeof(candidate.status_entity));
            memset(candidate.filament_entity, 0, sizeof(candidate.filament_entity));
        }
        memset(candidate.url, 0, sizeof(candidate.url));
        copy_str(candidate.url, sizeof(candidate.url), url.c_str());
        if (!token.isEmpty()) {
            memset(candidate.token, 0, sizeof(candidate.token));
            copy_str(candidate.token, sizeof(candidate.token), token.c_str());
        }
        candidate.enabled = !server.hasArg("enabled") || server.arg("enabled") == "1";
        if (server.hasArg("source")) {
            const String source = server.arg("source");
            if (source == "poll") candidate.source = HA_SOURCE_POLL;
            else if (source == "push") candidate.source = HA_SOURCE_PUSH;
            else valid = false;
        }
    }
    if (!valid || !ha_configured(candidate) || !ha_base_config_valid(candidate)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请填写有效的 HTTP 或 HTTPS 地址和令牌，实体可在连接后选择\"}");
        return;
    }
    if (!ha_apply_config(server, candidate, HaChange::Connection)) return;
    if (candidate.enabled) {
        if (ha_ensure_entity_mutex() && ha_queue_entity_page(ha_connection_generation, 0, true)) ha_sync_worker();
        LOG_MAIN("[ha] 连接信息已保存，正在验证连接和发现实体");
    }
    server.send(200, "application/json", String(R"({"ok":true,"generation":)") + String(ha_connection_generation) +
                (candidate.enabled ? ",\"msg\":\"连接信息已保存，正在加载实体列表\"}" :
                                     ",\"msg\":\"Home Assistant 状态读取已停用\"}"));
}

/**
 * 保存已选择的 HA 实体并开始状态轮询
 * @param server Web 服务对象
 * 校验连接代次，两个打印传感器必选且不同；耗材实体可选，省略字段保留原选择，空串清除
 */
static void handle_ha_selection(WebServer &server) {
    uint32_t generation = 0;
    if (!ha_argument_uint(server, "generation", generation) || generation != ha_connection_generation) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"HA 连接配置已改变，请重新读取配置和实体列表\"}");
        return;
    }
    const char *keys[] = {"stage_entity", "status_entity", "filament_entity", "generation"};
    bool valid = ha_fields_valid(server, keys, 4) && ha_configured(ha_config);
    HaConfig candidate = ha_config;
    char *destinations[] = {candidate.stage_entity, candidate.status_entity};
    for (unsigned i = 0; i < 2; ++i) {
        const String value = server.arg(keys[i]);
        if (!server.hasArg(keys[i]) || value.length() >= sizeof(candidate.stage_entity) ||
            value.length() != strlen(value.c_str())) { valid = false; continue; }
        memset(destinations[i], 0, sizeof(candidate.stage_entity));
        copy_str(destinations[i], sizeof(candidate.stage_entity), value.c_str());
    }
    if (!valid || !ha_base_config_valid(candidate) || !ha_entities_selected(candidate) ||
        !strcmp(candidate.stage_entity, candidate.status_entity)) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请选择不同的当前阶段和打印状态传感器\"}");
        return;
    }
    if (server.hasArg("filament_entity")) {
        const String value = server.arg("filament_entity");
        if (value.length() >= sizeof(candidate.filament_entity) || value.length() != strlen(value.c_str()) ||
            !ha_entity_valid(value.c_str(), "binary_sensor.")) {
            server.send(400, "application/json", "{\"ok\":false,\"msg\":\"挤出机耗材状态必须选择二元传感器\"}");
            return;
        }
        memset(candidate.filament_entity, 0, sizeof(candidate.filament_entity));
        copy_str(candidate.filament_entity, sizeof(candidate.filament_entity), value.c_str());
    }
    if (!ha_apply_config(server, candidate, HaChange::Selection)) return;
    LOG_MAIN("[ha] 实体选择已保存，状态读取%s", candidate.enabled ? "启用" : "停用");
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"实体选择已保存\"}");
}

/**
 * 返回一页实体候选或后台加载进度
 * @param server Web 服务对象
 * 只保留一个有界小页，浏览器按 next_offset 合并；其他客户端占用缓存时返回等待，回调不等待 HA 网络
 * 显式刷新和改连接会作废旧响应，已取走的页允许后续请求替换
 */
static void handle_ha_entities(WebServer &server) {
    server.sendHeader("Cache-Control", "no-store");
    const char *keys[] = {"offset", "generation", "refresh"};
    uint32_t offset = 0, generation = 0;
    if (!ha_fields_valid(server, keys, 3) || !ha_argument_uint(server, "offset", offset) || offset > 100000u ||
        (server.hasArg("refresh") && server.arg("refresh") != "1")) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"实体分页参数无效\"}");
        return;
    }
    if (!ha_argument_uint(server, "generation", generation) || generation != ha_connection_generation) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"HA 连接配置已改变，请重新读取配置\"}");
        return;
    }
    if (!ha_config.enabled) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"请先启用打印机状态读取\"}");
        return;
    }
    if (!ha_configured(ha_config)) {
        server.send(409, "application/json", "{\"ok\":false,\"msg\":\"请先保存 HA 地址和令牌\"}");
        return;
    }
    if (!ha_ensure_entity_mutex() || !ha_queue_entity_page(generation, offset, server.hasArg("refresh"))) {
        server.send(503, "application/json", "{\"ok\":false,\"msg\":\"实体列表暂时忙或内存不足，请稍后刷新\"}");
        return;
    }
    ha_sync_worker();
    if (!ha_task || xSemaphoreTake(ha_entity_mutex, 0) != pdTRUE) {
        server.send(503, "application/json", "{\"ok\":false,\"msg\":\"实体列表暂时忙或内存不足，请稍后刷新\"}");
        return;
    }
    const bool matching = ha_entity_page.generation == generation && ha_entity_page.offset == offset;
    const bool ready = matching && ha_entity_page.ready;
    JsonDocument doc;
    doc["generation"] = generation;
    doc["offset"] = offset;
    doc["loading"] = !matching || ha_entity_page.loading;
    doc["ready"] = ready;
    doc["error"] = matching ? ha_entity_page.error : "";
    if (JsonDocument page; ready && Json::parse(page, ha_entity_page.body.c_str(), ha_entity_page.body.length())) {
        for (const JsonPairConst pair : page.as<JsonObjectConst>()) doc[pair.key()] = pair.value();
    } else {
        doc["total"] = 0;
        doc["next_offset"] = nullptr;
        doc["entities"].to<JsonArray>();
    }
    if (matching && !ha_entity_page.loading) {
        ha_entity_page.delivered = true;
        if (ha_entity_page.ready) {
            ha_entity_page.ready = false;
            ha_entity_page.body = String();
        }
    }
    xSemaphoreGive(ha_entity_mutex);
    ha_sync_worker();
    String json;
    Json::write(doc, json);
    server.send(200, "application/json", json);
}

/**
 * 判断 HA 是否确认打印机正在打印
 * @return HA 已启用、配置完整且两项新鲜状态分别为 printing 和 running 时返回 true
 * 只读取加锁快照，不等待网络；WiFi 断开、读取失败或状态过期时不允许霍尔停转和五通持续压下检测
 */
bool home_assistant_printing() {
    HaStatus status;
    portENTER_CRITICAL(&ha_lock);
    status = ha_status;
    const bool enabled = ha_config.enabled && ha_configured(ha_config) && ha_entities_selected(ha_config);
    portEXIT_CRITICAL(&ha_lock);
    return enabled && WiFi.status() == WL_CONNECTED && status.connected && status.sampled &&
           millis() - status.received < ha_fresh_ms(status.stage, status.print_status) &&
           ha_printing_state(status.stage, status.print_status);
}

/**
 * 读取风扇联动所需的 HA 打印任务状态
 * @return 当前配置代次及有效期内的状态，离线或过期返回不可用
 * 仅读取已发布的状态快照，由主循环消费，不等待网络
 */
FanPrintSample home_assistant_fan_state() {
    portENTER_CRITICAL(&ha_lock);
    const uint32_t generation = ha_generation;
    const bool enabled = ha_config.enabled;
    const auto state = ha_status.fan_print;
    const uint32_t received = ha_status.fan_print_received;
    const uint32_t fresh_ms = ha_fresh_ms(ha_status.stage, ha_status.print_status);
    portEXIT_CRITICAL(&ha_lock);
    const bool fresh = enabled && WiFi.status() == WL_CONNECTED && millis() - received < fresh_ms;
    return {.state = fresh ? state : FanPrintState::Unavailable, .generation = generation};
}

/**
 * 向状态对象写入 HA 快照
 * @param out 目标 JSON 对象
 * 耗材状态只为显示，未选、读取异常或过期时返回 null；未配置时只写 configured 字段
 */
void home_assistant_append_status(JsonObject out) {
    HaStatus status;
    portENTER_CRITICAL(&ha_lock);
    status = ha_status;
    const bool configured = ha_configured(ha_config);
    const bool selected = ha_entities_selected(ha_config);
    const bool filament_selected = ha_config.filament_entity[0];
    const bool enabled = ha_config.enabled;
    const bool push = ha_source_is_push(ha_config);
    portEXIT_CRITICAL(&ha_lock);
    const uint32_t now = millis(), age = now - status.received;
    const bool connected = enabled && WiFi.status() == WL_CONNECTED && status.connected;
    const uint32_t fresh_ms = ha_fresh_ms(status.stage, status.print_status);
    const bool fresh = connected && status.sampled && age < fresh_ms;
    const bool filament_fresh = filament_selected && fresh && now - status.filament.received < fresh_ms;
    JsonObject ha = out["home_assistant"].to<JsonObject>();
    ha["configured"] = configured;
    if (configured) {
        ha["source"] = push ? "push" : "poll";
        ha["selected"] = selected;
        ha["filament_selected"] = filament_selected;
        ha["enabled"] = enabled;
        ha["connected"] = connected;
        ha["fresh"] = fresh;
        ha["age_ms"] = status.sampled ? static_cast<int32_t>(age) : -1;
        ha["stage"] = status.stage;
        ha["print_status"] = status.print_status;
        if (filament_fresh && status.filament.value != HaFilament::Unknown)
            ha["extruder_filament"] = status.filament.value == HaFilament::Present;
        else ha["extruder_filament"] = nullptr;
        ha["error"] = status.error;
    }
}

/**
 * 检查 HA 通道接口开关，关闭时已添加的集成也不能操作设备
 * @param server Web 服务对象
 * @return 可继续处理请求时返回 true，否则已回复错误
 */
static bool require_ha_controls(WebServer &server) {
    if (ha_controls_enabled()) return true;
    server.send(403, "application/json", "{\"ok\":false,\"msg\":\"未启用 HA 通道控制\"}");
    return false;
}

/**
 * 向 HA 返回设备诊断、在线环境读数及有效通道状态，不暴露访问码或令牌
 * @param server Web 服务对象
 */
static void handle_ha_channels(WebServer &server) {
    if (!require_ha_controls(server)) return;
    const bool wifi_connected = WiFi.status() == WL_CONNECTED;
    const String ip_address = wifi_connected ? WiFi.localIP().toString() : String();
    const auto &env = env_sensor_status();
    const uint32_t uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000LL);
    JsonDocument doc;
    doc["id"] = ha_device_id();
    JsonObject device = doc["device"].to<JsonObject>();
    device["ip"] = ip_address;
    device["uptime_s"] = uptime_s;
    device["version"] = FW_VERSION;
    device["build"] = FW_BUILD;
    device["target"] = FW_TARGET;
    if (wifi_connected) device["rssi"] = WiFi.RSSI();
    else device["rssi"] = nullptr;
    JsonObject env_out = device["env"].to<JsonObject>();
    env_out["aht20"] = env.aht20_online;
    if (env.aht20_online && env.aht20_valid) env_out["aht_temp"] = Json::round(env.temperature_c, 2);
    else env_out["aht_temp"] = nullptr;
    if (env.aht20_online && env.aht20_valid) env_out["humidity"] = Json::round(env.humidity_pct, 2);
    else env_out["humidity"] = nullptr;
    env_out["bmp280"] = env.bmp280_online;
    if (env.bmp280_online && env.bmp280_valid) env_out["bmp_temp"] = Json::round(env.bmp_temperature_c, 2);
    else env_out["bmp_temp"] = nullptr;
    if (env.bmp280_online && env.bmp280_valid) env_out["pressure"] = Json::round(env.pressure_hpa, 2);
    else env_out["pressure"] = nullptr;
    JsonArray channels = doc["channels"].to<JsonArray>();
    for (int ch = 0; ch < active_channel_count(); ++ch) {
        JsonObject item = channels.add<JsonObject>();
        item["timeout"] = PULLBACK_TIMEOUT[ch];
        item["ready"] = BMCU_channel_motor_ready(ch);
    }
    String body;
    Json::write(doc, body);
    server.send(200, "application/json", body);
}

/**
 * 接收单通道进料或退料按钮，沿用设备已保存的手动时长、接线保护及主循环队列
 * @param server Web 服务对象
 */
static void handle_ha_motor(WebServer &server) {
    if (!require_ha_controls(server)) return;
    if (server.args() != 2 || !server.hasArg("motor") || (server.arg("dir") != "1" && server.arg("dir") != "-1")) {
        server.send(400, "application/json", "{\"ok\":false,\"msg\":\"请指定通道和点动方向\"}");
        return;
    }
    web_config_handle_manual_motor();
}

/**
 * 复用网页单通道退料超时的校验和保存，保持 HA 接口字段及启用条件
 * @param server Web 服务对象
 */
static void handle_ha_timeout(WebServer &server) {
    if (require_ha_controls(server)) web_config_save_channel_setting(true);
}

/**
 * 读取独立存储的 Home Assistant 配置
 * 在建立网络连接前调用，缺失、损坏或未知格式时保持默认配置
 */
void home_assistant_init() {
    ha_load_config();
}

/**
 * 启动 Home Assistant 后台网络任务
 * 根据已保存配置和状态来源按需创建任务，停用或推送模式不保留后台任务
 */
void home_assistant_start() {
    ha_sync_worker();
}

/**
 * 清除已保存的 Home Assistant 配置并重置运行状态
 * @return 保存及回读成功时返回 true；失败时保留运行配置
 */
bool home_assistant_reset() {
    constexpr HaConfig defaults;
    if (!ha_save_config(defaults)) return false;
    portENTER_CRITICAL(&ha_lock);
    ha_config = defaults;
    if (++ha_generation == 0) ++ha_generation;
    if (++ha_connection_generation == 0) ++ha_connection_generation;
    ha_status = HaStatus();
    portEXIT_CRITICAL(&ha_lock);
    if (ha_entity_mutex && xSemaphoreTake(ha_entity_mutex, 0) == pdTRUE) {
        ha_entity_page = HaEntityPage();
        xSemaphoreGive(ha_entity_mutex);
    }
    ha_sync_worker();
    return true;
}

/**
 * 注册 Home Assistant 通道开关、打印机状态配置、实体发现与通道控制路由
 * @param server Web 服务对象
 * 通道控制地址使用芯片唯一标识，避免地址变化后控制到另一台设备
 */
void home_assistant_register_routes(WebServer &server) {
    server.on("/api/home-assistant", HTTP_GET, [&server] { handle_ha_get(server); });
    server.on("/api/home-assistant", HTTP_POST, [&server] { handle_ha_save(server); });
    server.on("/api/home-assistant/controls", HTTP_POST, [&server] { handle_ha_controls(server); });
    server.on("/api/home-assistant/selection", HTTP_POST, [&server] { handle_ha_selection(server); });
    server.on("/api/home-assistant/entities", HTTP_GET, [&server] { handle_ha_entities(server); });
    server.on("/api/home-assistant/state", HTTP_POST, [&server] { handle_ha_state(server); });
    server.on("/api/home-assistant/channels", HTTP_GET, [&server] { handle_ha_channels(server); });
    const String ha_base = "/api/home-assistant/channels/" + ha_device_id();
    server.on((ha_base + "/motor").c_str(), HTTP_POST, [&server] { handle_ha_motor(server); });
    server.on((ha_base + "/timeout").c_str(), HTTP_POST, [&server] { handle_ha_timeout(server); });
}

#endif
