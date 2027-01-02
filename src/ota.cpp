#include "ota.h"

#if defined(ARDUINO_ARCH_ESP32)

#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <freertos/semphr.h>
#include <cctype>
#include <cstring>

#include "json_utils.h"
#include "log_bus.h"
#include "platform.h"
#include "settings_storage.h"
#include "version.h"
#include "BMCU.h"
#include "str_utils.h"
#include "tls_heap.h"
#include "web_config.h"

// ============================================================
// OTA：在线检查/更新 + 本地上传
// ============================================================
// 从 manifest 解析出的固件下载地址；为空表示当前没有可用更新
static String g_ota_url;
// manifest 中固件的 32 位 MD5；下载时交给 Update.setMD5() 校验
static String g_ota_md5;
// 服务器清单中的版本号，用于和 FW_VERSION 比较
static String g_ota_ver;
// 服务器清单中的更新说明，展示在网页更新卡片
static String g_ota_notes;
// 固件声明的字节数；0 表示清单未提供，下载时跳过长度比对
static size_t g_ota_size = 0;
// 自动模式按顺序尝试；代理只转发 GitHub Release 下载地址
static constexpr char *const OTA_SOURCE_NAMES[] = {"GitHub Pages", "GitHub 直连", "ghfast.top", "gh-proxy.com", "gh.llkk.cc"};
static constexpr char *const OTA_PROXY_PREFIXES[] = {"", "", "https://ghfast.top/", "https://gh-proxy.com/", "https://gh.llkk.cc/"};
static constexpr int OTA_SOURCE_COUNT = 5;
static int g_ota_source = -1;
// 仅纯文件名允许在官方渠道间回退；版本、大小和 MD5 始终保持不变
static String g_ota_file;
// 仅 progress=1 请求使用逐行 JSON 回传；普通 API 请求仍返回单个 JSON
static bool g_ota_streaming = false;
static String g_ota_progress_source;
static constexpr char OTA_WIFI_REQUIRED[] = "请先将设备连接到 WiFi";

namespace {
    // 版本检查独占 OTA 清单缓存；运行期间拒绝安装请求，进度与结果通过互斥锁交给主循环
    struct OtaCheckState {
        uint32_t id = 0;
        bool running = false;
        String base, progress, result;
    };
}
static OtaCheckState ota_check;
static SemaphoreHandle_t ota_check_mutex = nullptr;

/**
 * 查询后台版本检查是否仍占用 OTA 清单缓存
 * @return 正在检查或状态暂时被锁定时返回 true
 */
bool ota_check_running() {
    if (!ota_check_mutex) return false;
    if (xSemaphoreTake(ota_check_mutex, 0) != pdTRUE) return true;
    const bool running = ota_check.running;
    xSemaphoreGive(ota_check_mutex);
    return running;
}

/**
 * 按请求参数开启 OTA 进度响应
 * @param server Web 服务对象
 * 通过当前连接分块回传，避免同步更新期间另开轮询请求
 */
static void ota_progress_begin(WebServer &server) {
    g_ota_streaming = server.arg("progress") == "1";
    g_ota_progress_source = "";
    if (!g_ota_streaming) return;
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("X-Accel-Buffering", "no");
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "application/x-ndjson; charset=utf-8", "");
    server.client().setNoDelay(true);
}

/**
 * 回传当前 OTA 阶段与实际传输字节数
 * @param server Web 服务对象
 * @param stage 阶段标识
 * @param msg 当前操作说明
 * @param loaded 已处理字节数
 * @param total 总字节数；0 表示当前阶段没有可计算的百分比
 */
static void ota_progress(WebServer &server, const char *stage, const String &msg, const size_t loaded = 0, const size_t total = 0) {
    if (!g_ota_streaming || !server.client().connected()) return;
    JsonDocument doc;
    doc["event"] = "progress";
    doc["stage"] = stage;
    doc["msg"] = msg;
    doc["source"] = g_ota_progress_source;
    doc["loaded"] = static_cast<unsigned long>(loaded);
    doc["total"] = static_cast<unsigned long>(total);
    String j;
    Json::write(doc, j);
    j += '\n';
    server.sendContent(j);
    hal_watchdog_feed();
}

/**
 * 发布清单检查阶段，后台检查只更新快照，安装流程沿用当前 HTTP 进度响应
 * @param server Web 服务对象
 * @param background 是否由版本检查任务调用
 * @param stage 阶段标识
 * @param msg 当前阶段说明
 */
static void ota_manifest_progress(WebServer &server, const bool background, const char *stage, const String &msg) {
    if (!background) {
        ota_progress(server, stage, msg);
        return;
    }
    JsonDocument doc;
    doc["stage"] = stage;
    doc["msg"] = msg;
    doc["source"] = g_ota_progress_source;
    String progress;
    Json::write(doc, progress);
    xSemaphoreTake(ota_check_mutex, portMAX_DELAY);
    ota_check.progress = std::move(progress);
    xSemaphoreGive(ota_check_mutex);
}

/**
 * 结束 OTA 请求并返回最终结果
 * @param server Web 服务对象
 * @param status 普通 JSON 响应的 HTTP 状态码
 * @param data 最终结果 JSON
 * 流式响应以 result 事件及空块结束，已发送响应头后的失败由 data.ok 表达
 */
static void ota_send_result(WebServer &server, const int status, const String &data) {
    if (g_ota_streaming) {
        server.sendContent(R"({"event":"result","data":)" + data + "}\n");
        server.sendContent("");
    } else {
        server.send(status, "application/json", data);
    }
    g_ota_streaming = false;
    g_ota_progress_source = "";
}

/**
 * 获取 OTA 服务基础地址
 * @return 去掉首尾空白和末尾斜杠的地址
 * 用于拼接 manifest.json 和相对固件路径
 */
static String ota_base() {
    String b = OTA_URL;
    b.trim();
    while (b.endsWith("/")) b.remove(b.length() - 1);
    return b;
}

/**
 * 生成内置渠道的清单或固件目录
 * @param source 内置渠道编号
 * @param version 固件版本；空串表示查询最新清单
 * @return 对应渠道的下载目录
 * Release 固件固定到版本标签，避免 latest 在下载期间变化
 */
static String ota_source_base(const int source, const String &version = "") {
    if (source == 0) return DEFAULT_OTA_URL;
    const String base = String(OTA_PROXY_PREFIXES[source]) + "https://github.com/tsimplez/bmcu-esp/releases";
    return base + (version.length() ? "/download/v" + version : String("/latest/download"));
}

/**
 * 识别已保存地址对应的内置渠道
 * @param base 去掉末尾斜杠的更新源目录
 * @return 内置编号，-1 表示自定义源
 * 默认 Pages 地址代表自动模式，其余地址固定使用用户选择的渠道
 */
static int ota_source_index(const String &base) {
    for (int i = 0; i < OTA_SOURCE_COUNT; ++i)
        if (base == ota_source_base(i)) return i;
    return -1;
}

// a 比 b 新返回 true（按 . 分段比数字，1.0.10 > 1.0.9）
/**
 * 比较两个版本号的新旧
 * @param a 待比较版本
 * @param b 基准版本
 * @return true 表示 a 比 b 新
 * 按点分段比较数字，可正确处理 1.0.10 > 1.0.9
 */
static bool version_newer(const String &a, const String &b) {
    int ia = 0, ib = 0;
    while (ia < static_cast<int>(a.length()) || ib < static_cast<int>(b.length())) {
        int va = 0, vb = 0;
        while (ia < static_cast<int>(a.length()) && a[ia] != '.') { if (isdigit(static_cast<unsigned char>(a[ia]))) va = va * 10 + (a[ia] - '0'); ia++; }
        while (ib < static_cast<int>(b.length()) && b[ib] != '.') { if (isdigit(static_cast<unsigned char>(b[ib]))) vb = vb * 10 + (b[ib] - '0'); ib++; }
        if (va != vb) return va > vb;
        if (ia < static_cast<int>(a.length())) ia++;
        if (ib < static_cast<int>(b.length())) ib++;
    }
    return false;
}

/**
 * 校验 OTA 版本号格式
 * @param v 版本字符串
 * @return true 表示格式有效
 * 要求 YY.MM.DD 或 YY.MM.DD.修订号格式
 */
static bool version_valid(const String &v) {
    int groups = 1, digits = 0;
    for (unsigned int i = 0; i < v.length(); i++) {
        if (v[i] == '.') {
            if (digits < 1 || digits > (groups == 4 ? 3 : 2) || groups >= 4) return false;
            groups++;
            digits = 0;
        } else if (isdigit(static_cast<unsigned char>(v[i]))) {
            digits++;
        } else return false;
    }
    return (groups == 3 && digits == 2) || (groups == 4 && digits >= 1 && digits <= 3);
}

// ---- HTTP ----
/**
 * 记录 OTA 可用于 TLS 的内部堆状态
 * @param stage 当前检查阶段
 * 输出 TLS 预检使用的内部 RAM 空闲总量和最大连续空闲块，便于区分总量不足与堆碎片
 */
static void ota_log_tls_heap(const char *stage) {
    const TlsHeap heap;
    LOG_MAIN("[ota] TLS 内存（%s）: free=%lu, largest=%lu 字节", stage,
             static_cast<unsigned long>(heap.info.total_free_bytes),
             static_cast<unsigned long>(heap.info.largest_free_block));
}

/**
 * 在创建 HTTPS 客户端前检查内部堆余量
 * @param url 请求地址
 * @param err 检查失败原因
 * @param resource 当前请求资源名称
 * 与 HA 共用 TLS 握手的内部堆余量和连续块门槛，HTTP 请求不受此限制
 * @return 内存满足要求或请求使用 HTTP 时返回 true
 */
static bool ota_tls_memory_preflight(const String &url, String &err, const char *resource) {
    if (!url.startsWith("https://")) return true;

    const TlsHeap heap;
    LOG_MAIN("[ota] TLS 内存预检（%s）: free=%lu, largest=%lu 字节", resource,
             static_cast<unsigned long>(heap.info.total_free_bytes),
             static_cast<unsigned long>(heap.info.largest_free_block));
    if (heap.ready()) return true;

    err = String("内存预检未通过（空闲 ") + String(static_cast<unsigned long>(heap.info.total_free_bytes)) +
          " 字节，最大连续块 " + String(static_cast<unsigned long>(heap.info.largest_free_block)) + " 字节），暂不启动 HTTPS";
    return false;
}

/**
 * 创建 OTA HTTP 客户端
 * @param url 固件或清单地址
 * @return 新建的 WiFiClient 指针
 * HTTPS 使用 WiFiClientSecure 并限制握手等待，HTTP 使用普通客户端
 */
static WiFiClient *ota_make_client(const String &url) {
    if (url.startsWith("https")) {
        auto *c = new WiFiClientSecure();
        c->setInsecure();  // 不校验证书；省掉塞证书要用的几十 KB 内存
        c->setHandshakeTimeout(3);
        return c;
    }
    return new WiFiClient();
}

namespace {
    // client 是 new 出来的，但 HTTPClient 析构时还会再碰一次 _client->stop()，
    // 而 end() 只在 socket 还连着的时候才把 _client 置空（连接已断开时它不置空）
    // 所以 client 必须活得比 HTTPClient 久：用这个壳子持有，声明在 HTTPClient 前面，
    // 块内对象按声明逆序析构，正好保证「先 ~HTTPClient，再 delete client」
    class OtaClientHolder {
    public:
        /**
         * 构造 OTA 客户端持有器
         * @param url 请求地址
         * 按地址创建 HTTP 或 HTTPS 客户端，并保证其生命周期长于 HTTPClient
         */
        explicit OtaClientHolder(const String &url) : _client(ota_make_client(url)) {}
        /**
         * 析构 OTA 客户端持有器
         * 在 HTTPClient 析构之后释放底层网络客户端
         */
        ~OtaClientHolder() { delete _client; }
        /**
         * 获取底层网络客户端引用
         * @return 底层 WiFiClient 引用
         * 供 HTTPClient.begin() 使用
         */
        [[nodiscard]] WiFiClient &ref() const { return *_client; }

    private:
        WiFiClient *_client;
    };
}

/**
 * 打开 OTA 下载请求并分步处理重定向
 * @param server Web 服务对象
 * @param http HTTP 客户端
 * @param client 底层网络客户端
 * @param url 清单或固件地址
 * @param err 失败原因
 * @param resource 当前下载的资源名称
 * @param background 是否仅在后台读取清单；此时不访问运动状态或主循环看门狗
 * @param previous_failure 上一渠道的失败说明，空串表示首次尝试
 * @return true 表示服务器返回 HTTP 200
 * 每次请求前确认 WiFi 已连接，回传连接与跳转阶段，安装时检查设备状态并喂狗
 * 连接及读取各等待至多 2 秒，失败保留 TLS 诊断
 */
static bool ota_http_open(WebServer &server, HTTPClient &http, WiFiClient &client, const String &url, String &err, const char *resource,
                          const bool background = false, const String &previous_failure = "") {
    http.setConnectTimeout(2000);
    http.setTimeout(2000);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (!http.begin(client, url)) { err = "地址无法解析"; return false; }
    for (int redirects = 0; redirects <= 4; ++redirects) {
        if (WiFi.status() != WL_CONNECTED) { err = OTA_WIFI_REQUIRED; return false; }
        if (!background && !BMCU_can_maintain()) { err = "请先停止所有电机运动"; return false; }
        String progress = String(redirects ? "正在连接跳转后的服务器，获取" : "正在连接更新服务器，获取") + resource;
        if (!redirects && previous_failure.length()) progress = "上一渠道检查失败：" + previous_failure + "，" + progress;
        ota_manifest_progress(server, background, redirects ? "redirect" : "connect", progress);
        if (!background) hal_watchdog_feed();
        const int code = http.GET();
        if (!background) hal_watchdog_feed();
        if (code == HTTP_CODE_OK) return true;
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            if (const String location = http.getLocation(); redirects < 4 && location.length() && http.setURL(location)) continue;
            err = "重定向过多或跳转地址不受支持";
        } else if (code < 0) {
            err = "连接失败（HTTP " + String(code) + ": " + HTTPClient::errorToString(code) + "）";
            if (url.startsWith("https://")) {
                ota_log_tls_heap("HTTPS 请求失败后");
                char tls_error[128] = {};
                if (const int tls_code = static_cast<WiFiClientSecure &>(client).lastError(tls_error, sizeof(tls_error))) err += "，TLS " + String(tls_code) + ": " + tls_error;
            }
        } else err = "服务器返回 HTTP " + String(code);
        return false;
    }
    return false;
}

/**
 * 执行 OTA HTTP GET 请求
 * @param server Web 服务对象
 * @param url 请求地址
 * @param body 响应正文
 * @param err 错误信息
 * @param background 是否由后台版本检查任务调用
 * @param previous_failure 上一渠道的失败说明，空串表示首次尝试
 * @return true 表示请求成功
 * 回传清单下载阶段；清单必须有长度且不超过 8 KB，避免代理错误页占满内存
 */
static bool ota_http_get(WebServer &server, const String &url, String &body, String &err, const bool background = false,
                         const String &previous_failure = "") {
    if (!ota_tls_memory_preflight(url, err, "版本清单")) return false;
    const OtaClientHolder client(url);
    HTTPClient http;
    if (!ota_http_open(server, http, client.ref(), url, err, "版本清单", background, previous_failure)) {
        http.end();
        return false;
    }
    if (!background && !BMCU_can_maintain()) {
        err = "下载前检测到打印机通信或电机动作";
        http.end();
        return false;
    }
    const int length = http.getSize();
    if (length <= 0 || length > 8192) {
        err = "清单长度无效或超过 8 KB";
        http.end();
        return false;
    }
    ota_manifest_progress(server, background, "manifest", "正在下载版本清单");
    body = http.getString();
    if (!background) hal_watchdog_feed();
    http.end();
    if (body.length() != static_cast<unsigned int>(length)) { err = "清单下载不完整"; return false; }
    return true;
}

/**
 * 获取并解析 OTA 清单
 * @param server Web 服务对象
 * @param base 当前尝试的更新源目录
 * @param source 内置渠道编号；-1 为自定义
 * @param err 错误信息
 * @param background 是否由后台版本检查任务调用
 * @param previous_failure 上一渠道的失败说明，空串表示首次尝试
 * @return true 表示成功取得当前板型固件信息
 * 读取 manifest.json，回传解析阶段，提取目标平台的 url、md5、version、notes 和 size，并校验版本与 MD5 格式
 */
static bool ota_fetch_manifest_from(WebServer &server, const String &base, const int source, String &err, const bool background = false,
                                    const String &previous_failure = "") {
    g_ota_url = g_ota_md5 = g_ota_ver = g_ota_notes = g_ota_file = "";
    g_ota_size = 0;
    g_ota_source = -1;
    String body;
    if (!ota_http_get(server, base + "/manifest.json", body, err, background, previous_failure)) return false;
    ota_manifest_progress(server, background, "manifest", "正在解析版本清单并核对板型");

    JsonDocument manifest;
    Json::parse(manifest, body.c_str(), body.length());
    const JsonVariantConst target = manifest[FW_TARGET];
    if (!target.is<JsonObjectConst>()) {
        err = "清单里没有 " + String(FW_TARGET) + " 对应的固件";
        return false;
    }

    Json::string(target, "url", g_ota_url);
    Json::string(target, "md5", g_ota_md5);
    Json::string(target, "version", g_ota_ver);
    if (Json::has(target, "notes") && !Json::string(target, "notes", g_ota_notes)) {
        err = "当前板型清单中的 notes 无效";
        return false;
    }
    if (!version_valid(g_ota_ver)) {
        err = "当前板型清单的 version 无效，应为 YY.MM.DD[.修订号]";
        return false;
    }

    // 清单里可能写的是大写 MD5，Update 库是拿小写十六进制摘要去比对的，统一转小写
    g_ota_md5.trim();
    g_ota_md5.toLowerCase();
    if (g_ota_md5.length() != 32) {
        err = "当前板型清单缺少有效的 md5";
        return false;
    }
    for (unsigned int i = 0; i < g_ota_md5.length(); i++) {
        if (!isxdigit(static_cast<unsigned char>(g_ota_md5[i]))) {
            err = "当前板型清单中的 md5 无效";
            return false;
        }
    }

    uint32_t size = 0;
    if (Json::has(target, "size") && !Json::uint(target, "size", size)) {
        err = "当前板型清单中的 size 无效";
        return false;
    }
    g_ota_size = size;

    g_ota_url.trim();
    if (source >= 0 && g_ota_url.length() && g_ota_url.indexOf('/') < 0 &&
        g_ota_url.indexOf('\\') < 0 && g_ota_url.indexOf(':') < 0 &&
        g_ota_url.indexOf('?') < 0 && g_ota_url.indexOf('#') < 0 && g_ota_url.indexOf("..") < 0) {
        g_ota_file = g_ota_url;
        g_ota_url = ota_source_base(source, g_ota_ver) + "/" + g_ota_file;
    }
    if (g_ota_url.length() && !g_ota_url.startsWith("http")) {
        g_ota_url = base + "/" + g_ota_url;  // 清单里允许只写文件名
    }
    if (!g_ota_url.length()) {
        err = "清单里没有写 url";
        return false;
    }
    g_ota_source = source;
    return true;
}

/**
 * 按用户设置获取第一个有效的 OTA 清单
 * @param server Web 服务对象
 * @param err 检查失败原因，渠道均失败时包含最后尝试的渠道
 * @param background 是否在后台使用启动时保存的更新源快照
 * @return true 表示已取得有效清单
 * WiFi 断开时停止尝试，自动模式顺序回退，固定或自定义源只尝试一次
 * 回传当前渠道和失败原因，失败时清空下载信息
 */
static bool ota_fetch_manifest(WebServer &server, String &err, const bool background = false) {
    const String base = background ? ota_check.base : ota_base();
    const int selected = ota_source_index(base);
    const int count = selected == 0 ? OTA_SOURCE_COUNT : 1;
    String previous_failure;
    for (int i = 0; i < count; ++i) {
        if (WiFi.status() != WL_CONNECTED) {
            err = OTA_WIFI_REQUIRED;
            break;
        }
        const int source = selected == 0 ? i : selected;
        const String name = source >= 0 ? OTA_SOURCE_NAMES[source] : "自定义";
        const String candidate = selected == 0 ? ota_source_base(source) : base;
        g_ota_progress_source = name;
        err = "";
        if (!candidate.length()) err = "还没有配置更新源地址";
        else if (ota_fetch_manifest_from(server, candidate, source, err, background, previous_failure)) {
            LOG_MAIN("[ota] 已选渠道: %s", name.c_str());
            return true;
        }
        if (WiFi.status() != WL_CONNECTED) {
            err = OTA_WIFI_REQUIRED;
            break;
        }
        LOG_MAIN("[ota] 渠道 %s 检查失败: %s", name.c_str(), err.c_str());
        err = name + "：" + err;
        previous_failure = err;
        ota_manifest_progress(server, background, "retry", "渠道检查失败：" + err + (i + 1 < count ? "，准备切换渠道" : ""));
        if (!background && !BMCU_can_maintain()) break;
    }
    g_ota_url = g_ota_md5 = g_ota_ver = g_ota_notes = g_ota_file = "";
    g_ota_size = 0;
    g_ota_source = -1;
    if (selected == 0 && err != OTA_WIFI_REQUIRED) err = "自动渠道检查失败，最后尝试 " + err;
    return false;
}

/**
 * 生成 OTA 错误 JSON
 * @param msg 错误文本
 * @return {"ok":false,"msg":"..."} 格式字符串
 * 统一网页接口的错误响应格式
 */
static String ota_json_err(const String &msg) {
    return Json::message(false, msg.c_str());
}

/**
 * 检查安装固件前设备是否空闲
 * @param server Web 服务对象
 * @return true 表示允许继续
 * 拒绝与后台版本检查并发安装，再复用 web_config_maintenance_required() 的检查和 409 响应
 */
static bool ota_require_stopped(WebServer &server) {
    if (ota_check_running()) {
        server.send(409, "application/json", ota_json_err("正在检查更新，请等待检查结束后再安装"));
        return false;
    }
    return web_config_maintenance_required();
}

// ---- 检查更新 ----
/**
 * 在后台读取版本清单并发布最终结果
 * @param arg Web 服务对象指针，由启动任务时传入
 * 独占清单缓存，不主动访问 WebServer 或运动状态，网络对象析构后释放任务
 */
static void ota_check_worker(void *arg) {
    WebServer &server = *static_cast<WebServer *>(arg);
    {
        String err, result;
        if (!ota_fetch_manifest(server, err, true)) {
            LOG_MAIN("[ota] 检查更新失败: %s", err.c_str());
            result = ota_json_err(err);
        } else {
            const bool has = version_newer(g_ota_ver, String(FW_VERSION));
            JsonDocument doc;
            doc["ok"] = true;
            doc["current"] = FW_VERSION;
            doc["target"] = FW_TARGET;
            doc["source"] = g_ota_source >= 0 ? OTA_SOURCE_NAMES[g_ota_source] : "自定义";
            doc["latest"] = g_ota_ver;
            doc["has_update"] = has;
            doc["notes"] = g_ota_notes;
            doc["size"] = static_cast<unsigned long>(g_ota_size);
            doc["md5"] = g_ota_md5;
            doc["url"] = g_ota_url;
            Json::write(doc, result);
            LOG_MAIN("[ota] 检查更新: 本机 %s, 服务器 %s, %s", FW_VERSION, g_ota_ver.c_str(),
                     has ? "有新版" : "已是最新");
        }
        xSemaphoreTake(ota_check_mutex, portMAX_DELAY);
        ota_check.result = std::move(result);
        ota_check.running = false;
        xSemaphoreGive(ota_check_mutex);
    }
    vTaskDelete(nullptr);
}

/**
 * 返回后台版本检查的进度或结果快照
 * @param server Web 服务对象
 * GET 必须携带当前任务 id，过期或无效 id 返回 409，锁外发送响应以免阻塞后台任务
 */
static void ota_check_send_status(WebServer &server) {
    if (!ota_check_mutex) {
        server.send(409, "application/json", ota_json_err("没有可查询的版本检查，请重新检查"));
        return;
    }
    xSemaphoreTake(ota_check_mutex, portMAX_DELAY);
    const bool valid = ota_check.id &&
                       (server.method() != HTTP_GET || server.arg("id") == String(ota_check.id));
    String response;
    if (valid) {
        JsonDocument doc;
        doc["ok"] = true;
        doc["id"] = ota_check.id;
        doc["running"] = ota_check.running;
        doc["progress"] = serialized(ota_check.progress.c_str());
        if (ota_check.result.length()) doc["result"] = serialized(ota_check.result.c_str());
        else doc["result"] = nullptr;
        Json::write(doc, response);
    }
    xSemaphoreGive(ota_check_mutex);
    server.send(valid ? 200 : 409, "application/json",
                valid ? response : ota_json_err("版本检查已失效，请重新检查"));
}

/**
 * 启动或查询后台版本检查，无需进入维护状态
 * @param server Web 服务对象
 * POST 在 WiFi 已连接时创建任务或加入正在执行的检查，GET 按 id 轮询
 * 关闭自动提示时仅 force=1 启动检查
 */
static void handle_ota_check(WebServer &server) {
    server.sendHeader("Cache-Control", "no-store");
    if (server.method() == HTTP_GET) {
        ota_check_send_status(server);
        return;
    }
    if (OTA_NOTIFY == 0 && server.arg("force") != "1") {
        server.send(200, "application/json", "{\"ok\":true,\"skipped\":true}");
        return;
    }
    if (WiFi.status() != WL_CONNECTED) {
        server.send(503, "application/json", ota_json_err(OTA_WIFI_REQUIRED));
        return;
    }
    if (!ota_check_mutex) ota_check_mutex = xSemaphoreCreateMutex();
    if (!ota_check_mutex) {
        server.send(503, "application/json", ota_json_err("内存不足，无法启动版本检查"));
        return;
    }
    xSemaphoreTake(ota_check_mutex, portMAX_DELAY);
    const bool start = !ota_check.running;
    if (start) {
        if (++ota_check.id == 0) ++ota_check.id;
        ota_check.base = ota_base();
        ota_check.progress = "{\"stage\":\"check\",\"msg\":\"正在检查可用更新\"}";
        ota_check.result = "";
        ota_check.running = true;
    }
    xSemaphoreGive(ota_check_mutex);
    if (start && xTaskCreate(ota_check_worker, "ota_check", 8192, &server, 1, nullptr) != pdPASS) {
        xSemaphoreTake(ota_check_mutex, portMAX_DELAY);
        ota_check.result = ota_json_err("内存不足，无法启动版本检查");
        ota_check.running = false;
        xSemaphoreGive(ota_check_mutex);
        server.send(503, "application/json", ota_json_err("内存不足，无法启动版本检查"));
        return;
    }
    ota_check_send_status(server);
}

// ---- 在线更新：下载 → 写 flash → 重启 ----
/**
 * 从 URL 下载并写入固件
 * @param server Web 服务对象
 * @param url 本次尝试的固件地址
 * @param err 错误信息
 * @param retryable 是否允许换渠道重试
 * @return true 表示下载、校验和写入全部成功
 * 按实际写入字节数回传进度，并显示准备、等待数据和校验阶段；传输失败会中止本次写入，设备忙或 Flash 写入失败不换渠道重试
 */
static bool ota_flash_attempt(WebServer &server, const String &url, String &err, bool &retryable) {
    retryable = false;
    if (!ota_tls_memory_preflight(url, err, "固件下载")) return false;
    const OtaClientHolder client(url);
    HTTPClient http;
    if (!ota_http_open(server, http, client.ref(), url, err, "固件文件")) {
        retryable = BMCU_can_maintain();
        http.end();
        return false;
    }

    if (!BMCU_can_maintain()) {
        err = "下载前检测到打印机通信或电机动作";
        http.end();
        return false;
    }

    const int len = http.getSize();
    if (len <= 0) {
        retryable = true;
        err = "服务器必须提供 Content-Length，不支持分块传输";
        http.end();
        return false;
    }
    if (g_ota_size && g_ota_size != static_cast<size_t>(len)) {
        retryable = true;
        err = "固件大小与清单不一致";
        http.end();
        return false;
    }
    ota_progress(server, "prepare", "正在准备固件写入区域");
    if (!Update.begin(static_cast<size_t>(len))) {
        err = String("Update.begin 失败: ") + Update.errorString();
        http.end();
        return false;
    }
    if (!Update.setMD5(g_ota_md5.c_str())) {
        err = "固件 MD5 设置失败";
        Update.abort();
        http.end();
        return false;
    }

    WiFiClient *stream = http.getStreamPtr();
    uint8_t buf[1460];
    size_t written = 0;
    uint32_t last_rx = millis();
    uint32_t last_progress = last_rx;
    bool timeout = false;
    ota_progress(server, "download", "正在下载并写入固件", 0, static_cast<size_t>(len));

    while (true) {
        if (!BMCU_can_maintain()) {
            err = "更新期间检测到打印机通信或电机动作";
            break;
        }
        if (written >= (size_t)len) break;

        size_t want = sizeof(buf);
        if (static_cast<size_t>(len) - written < want) want = static_cast<size_t>(len) - written;

        int n = stream->readBytes(buf, want);
        if (n <= 0) {
            if (!http.connected() || millis() - last_rx > 15000) { timeout = true; break; }
            if (millis() - last_progress >= 1000) {
                ota_progress(server, "download", "正在等待服务器发送固件数据", written, static_cast<size_t>(len));
                last_progress = millis();
            }
            hal_watchdog_feed();
            delay(1);  // 等待数据时让出 CPU，避免空闲任务看门狗超时
            continue;
        }
        last_rx = millis();
        if (Update.write(buf, static_cast<size_t>(n)) != static_cast<size_t>(n)) {
            err = String("写入 Flash 失败: ") + Update.errorString();
            break;
        }
        written += static_cast<size_t>(n);
        if (millis() - last_progress >= 250 || written == static_cast<size_t>(len)) {
            ota_progress(server, "download", "正在下载并写入固件", written, static_cast<size_t>(len));
            last_progress = millis();
        }
        hal_watchdog_feed();
    }

    http.end();

    if (err.length()) { Update.abort(); return false; }
    if (timeout) { Update.abort(); err = "下载超时或连接中断"; retryable = true; return false; }
    if (written != static_cast<size_t>(len)) {
        Update.abort();
        err = "下载不完整（" + String(static_cast<unsigned long>(written)) + "/" + String(len) + " 字节）";
        retryable = true;
        return false;
    }
    if (!BMCU_can_maintain()) {
        Update.abort();
        err = "写入结束前检测到打印机通信或电机动作";
        return false;
    }
    ota_progress(server, "verify", "下载完成，正在校验固件完整性并完成写入");
    if (!Update.end()) {
        retryable = Update.getError() == UPDATE_ERROR_MD5;
        err = String("写入结束失败: ") + Update.errorString();
        Update.abort();
        return false;
    }
    return true;
}

/**
 * 下载固件并在自动模式下回退渠道
 * @param server Web 服务对象
 * @param err 最后一次失败原因
 * @return true 表示固件完整写入且校验通过
 * 回传每次使用的渠道和失败原因；优先使用取得清单的渠道，重试固定同一版本文件、大小和 MD5，自定义源不改写
 */
static bool ota_flash_from_url(WebServer &server, String &err) {
    const bool automatic = ota_source_index(ota_base()) == 0 && g_ota_file.length();
    const int first = g_ota_source;
    for (int attempt = -1; attempt < (automatic ? OTA_SOURCE_COUNT : 0); ++attempt) {
        if (attempt >= 0 && attempt == first) continue;
        const int source = attempt < 0 ? first : attempt;
        const String url = attempt < 0 ? g_ota_url : ota_source_base(source, g_ota_ver) + "/" + g_ota_file;
        const String name = source >= 0 ? OTA_SOURCE_NAMES[source] : "自定义";
        if (!BMCU_can_maintain()) { err = "请先停止所有电机运动"; return false; }
        bool retryable = false;
        err = "";
        LOG_MAIN("[ota] 下载渠道: %s", name.c_str());
        g_ota_progress_source = name;
        if (ota_flash_attempt(server, url, err, retryable)) {
            g_ota_url = url;
            g_ota_source = source;
            return true;
        }
        LOG_MAIN("[ota] 渠道 %s 下载失败: %s", name.c_str(), err.c_str());
        err = name + "：" + err;
        ota_progress(server, "retry", "下载失败：" + err);
        if (!retryable) break;
    }
    return false;
}

/**
 * 处理在线升级请求
 * @param server Web 服务对象
 * 确认 WiFi 已连接后检查清单和版本，仅当服务器版本更新时下载写入
 * progress=1 时回传阶段、字节进度和最终结果，成功后重启
 */
static void handle_ota_pull(WebServer &server) {
    if (!ota_require_stopped(server)) return;
    if (WiFi.status() != WL_CONNECTED) {
        server.send(503, "application/json", ota_json_err(OTA_WIFI_REQUIRED));
        return;
    }
    ota_progress_begin(server);
    ota_progress(server, "check", "正在重新检查版本与下载信息");
    String err;
    if (!ota_fetch_manifest(server, err)) {
        ota_send_result(server, 200, ota_json_err(err));
        return;
    }
    if (!BMCU_can_maintain()) {
        ota_send_result(server, 409, ota_json_err("请先停止打印、断开打印机总线并停止所有电机运动"));
        return;
    }
    if (!version_newer(g_ota_ver, String(FW_VERSION))) {
        ota_send_result(server, 200, ota_json_err("服务器上的版本不高于本机（" + g_ota_ver + "），已跳过"));
        return;
    }

    LOG_MAIN("[ota] 开始在线更新到 %s：%s", g_ota_ver.c_str(), g_ota_url.c_str());
    uint32_t t0 = millis();
    bool ok = ota_flash_from_url(server, err);

    if (!ok) {
        LOG_MAIN("[ota] 更新失败: %s", err.c_str());
        ota_send_result(server, 200, ota_json_err("更新失败：" + err));
        return;
    }

    LOG_MAIN("[ota] 更新成功（%lu ms），重启", static_cast<unsigned long>(millis() - t0));
    ota_progress(server, "reboot", "固件校验通过，准备重启设备");
    {
        JsonDocument doc;
        doc["ok"] = true;
        doc["version"] = g_ota_ver;
        doc["msg"] = String("已更新到 ") + g_ota_ver + "，设备即将重启";
        String body;
        Json::write(doc, body);
        ota_send_result(server, 200, body);
    }
    delay(1000);
    ESP.restart();
}

// ---- 本地升级：浏览器直接传 .bin ----
// 本次浏览器上传是否已失败；开始新上传时清零
static bool  ota_up_failed = false;
// 本地升级失败原因，用于日志和返回给网页的错误提示
static String ota_up_err;

/**
 * 处理浏览器固件上传
 * @param server Web 服务对象
 * 拒绝与版本检查并发安装，按开始、写入、结束、中断四个阶段驱动 Update，并喂狗和检查设备状态
 */
static void handle_ota_upload(WebServer &server) {
    HTTPUpload &up = server.upload();

    if (up.status == UPLOAD_FILE_START) {
        ota_up_failed = false;
        ota_up_err = "";
        if (ota_check_running()) {
            ota_up_failed = true;
            ota_up_err = "正在检查更新，请等待检查结束后再安装";
            return;
        }
        if (!BMCU_can_maintain()) {
            ota_up_failed = true;
            ota_up_err = "电机正在运动，拒绝更新";
            return;
        }
        LOG_MAIN("[ota] 开始接收固件上传: %s", up.filename.c_str());
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
            ota_up_failed = true;
            ota_up_err = String("Update.begin 失败: ") + Update.errorString();
        }
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!ota_up_failed && !BMCU_can_maintain()) {
            ota_up_failed = true;
            ota_up_err = "上传期间检测到打印机通信或电机动作";
            Update.abort();
        }
        if (!ota_up_failed && Update.write(up.buf, up.currentSize) != up.currentSize) {
            ota_up_failed = true;
            ota_up_err = String("写入 Flash 失败: ") + Update.errorString();
        }
        hal_watchdog_feed();  // 上传期间 loop 被占住，必须自己喂狗
    } else if (up.status == UPLOAD_FILE_END) {
        if (!ota_up_failed && !BMCU_can_maintain()) {
            ota_up_failed = true;
            ota_up_err = "上传结束前检测到打印机通信或电机动作";
            Update.abort();
        }
        if (!ota_up_failed && !Update.end(true)) {
            ota_up_failed = true;
            ota_up_err = String("写入结束失败: ") + Update.errorString();
        }
    } else if (up.status == UPLOAD_FILE_ABORTED) {
        Update.abort();
        ota_up_failed = true;
        ota_up_err = "上传被中断";
    }
}

/**
 * 处理本地升级完成回调
 * @param server Web 服务对象
 * 根据上传阶段记录的结果返回成功或失败，成功后重启设备
 */
static void handle_ota_upload_done(WebServer &server) {
    if (ota_up_failed) {
        LOG_MAIN("[ota] 本地升级失败: %s", ota_up_err.c_str());
        server.send(409, "application/json", ota_json_err("升级失败：" + ota_up_err));
        return;
    }
    LOG_MAIN("[ota] 本地升级成功，重启");
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"升级成功，设备即将重启\"}");
    delay(1000);
    ESP.restart();
}

/**
 * 解析 OTA 设置中的十进制整数
 * @param raw 表单文本
 * @param low 最小值
 * @param high 最大值
 * @param value 输出整数
 * @return 文本为完整十进制整数且在范围内时返回 true
 */
static bool ota_parse_number(const String &raw, const int low, const int high, int32_t &value) {
    if (raw.isEmpty()) return false;
    char *end;
    const long parsed = strtol(raw.c_str(), &end, 10);
    if (end != raw.c_str() + raw.length() || parsed < low || parsed > high) return false;
    value = parsed;
    return true;
}

/**
 * 回复 OTA 设置保存结果
 * @param server Web 服务对象
 * @param status HTTP 状态码
 * @param message 提示文本
 */
static void ota_reply_settings(WebServer &server, const int status, const char *message) {
    server.send(status, "application/json", Json::message(status == 200, message));
}

/**
 * 保存 OTA 更新源地址和自动检查开关，不会触发安装
 * @param server Web 服务对象
 * 只合并提交的字段；空地址保持原有默认渠道行为
 */
static void handle_ota_options_save(WebServer &server) {
    SettingsData candidate = settings_snapshot();
    int remaining = server.args();
    if (!remaining) return ota_reply_settings(server, 400, "更新设置无效");
    if (server.hasArg("otanotify")) {
        int32_t notify;
        if (!ota_parse_number(server.arg("otanotify"), 0, 1, notify)) return ota_reply_settings(server, 400, "更新设置无效");
        candidate.ota_notify = notify;
        --remaining;
    }
    if (server.hasArg("otaurl")) {
        String url = server.arg("otaurl");
        if (!url.c_str() || url.length() != strlen(url.c_str())) return ota_reply_settings(server, 400, "更新地址无效");
        url.trim();
        if (url.length() >= sizeof(candidate.ota_url)) return ota_reply_settings(server, 400, "更新地址过长");
        copy_str(candidate.ota_url, sizeof(candidate.ota_url), url.c_str());
        --remaining;
    }
    if (remaining) return ota_reply_settings(server, 400, "更新设置无效");
    if (candidate.ota_notify != OTA_NOTIFY || strcmp(candidate.ota_url, OTA_URL) != 0) {
        if (!settings_write_validated_snapshot(candidate))
            return ota_reply_settings(server, 500, "保存或回读校验失败，原配置仍生效");
        OTA_NOTIFY = candidate.ota_notify;
        copy_str(OTA_URL, sizeof(OTA_URL), candidate.ota_url);
    }
    ota_reply_settings(server, 200, "参数已保存");
}

/**
 * 注册 OTA 设置、检查、在线更新与本地升级路由
 * @param server Web 服务对象
 */
void ota_register_routes(WebServer &server) {
    server.on("/api/ota/options", HTTP_POST, [&server] { handle_ota_options_save(server); });
    server.on("/api/ota/check", HTTP_POST, [&server] { handle_ota_check(server); });
    server.on("/api/ota/check", HTTP_GET, [&server] { handle_ota_check(server); });
    server.on("/api/ota/pull", HTTP_POST, [&server] { handle_ota_pull(server); });
    server.on("/api/ota/upload", HTTP_POST, [&server] { handle_ota_upload_done(server); },
              [&server] { handle_ota_upload(server); });
}

#endif
