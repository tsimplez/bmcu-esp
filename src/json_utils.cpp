#include "json_utils.h"

#if defined(ARDUINO_ARCH_ESP32)

namespace {
    /**
     * 把 ArduinoJson 的序列化结果追加到 String，复用已预留的缓冲容量
     * ArduinoJson 内置的 String 写入器会先释放 String 缓冲，这里改为直接 concat
     */
    struct JsonStringWriter {
        String &out;

        /**
         * 写入单个字节
         * @param c 待写入字节
         * @return 写入成功返回 1，否则返回 0
         */
        size_t write(const uint8_t c) { return out.concat(static_cast<char>(c)) ? 1u : 0u; }

        /**
         * 写入一段字节
         * @param data 字节起始地址
         * @param length 字节数
         * @return 写入成功返回字节数，否则返回 0
         */
        size_t write(const uint8_t *data, const size_t length) {
            return out.concat(reinterpret_cast<const char *>(data), length) ? length : 0u;
        }
    };

    /**
     * 判断 JSON 文本是否恰好包含一个完整对象或数组，尾部只允许空白
     * @param text JSON 文本
     * @param length 文本字节数
     * @return 整段没有多余内容时返回 true
     * 顶层标量交给 ArduinoJson 自行校验，这里只拦住容器之后的多余内容
     */
    bool complete(const char *text, const size_t length) {
        size_t begin = 0, end = length;
        while (begin < end && isspace(static_cast<unsigned char>(text[begin]))) ++begin;
        while (end > begin && isspace(static_cast<unsigned char>(text[end - 1]))) --end;
        if (begin >= end) return false;
        if (text[begin] != '{' && text[begin] != '[') return true;
        int depth = 0;
        bool in_string = false, escaped = false;
        for (size_t i = begin; i < end; ++i) {
            const char c = text[i];
            if (in_string) {
                if (escaped) escaped = false;
                else if (c == '\\') escaped = true;
                else if (c == '"') in_string = false;
            } else if (c == '"') in_string = true;
            else if (c == '{' || c == '[') ++depth;
            else if (c == '}' || c == ']') {
                if (--depth == 0) return i + 1 == end;
                if (depth < 0) return false;
            }
        }
        return false;
    }
}

namespace Json {
    /**
     * 严格解析整段 JSON 文本
     * @param doc 接收解析结果的文档
     * @param text JSON 文本
     * @param length 文本字节数
     * @return 整段是一个合法 JSON 值时返回 true
     * ArduinoJson 默认忽略首个 JSON 值之后的内容，这里额外要求整段没有多余内容
     */
    bool parse(JsonDocument &doc, const char *text, const size_t length) {
        return text && deserializeJson(doc, text, length) == DeserializationError::Ok && complete(text, length);
    }

    /**
     * 读取 JSON 字符串字段
     * @param object JSON 对象
     * @param key 字段名
     * @param value 接收字符串的输出变量
     * @return 字段存在且为字符串时返回 true
     * 与 ArduinoJson 的 as<String>() 不同，缺失或类型不符时返回 false 而不是空串
     */
    bool string(const JsonVariantConst object, const char *key, String &value) {
        value = "";
        const JsonVariantConst field = object[key];
        if (!field.is<const char *>()) return false;
        value = field.as<const char *>();
        return true;
    }

    /**
     * 判断 JSON 对象是否包含指定字段
     * @param object JSON 对象
     * @param key 字段名
     * @return 字段存在时返回 true
     * ArduinoJson 7 的 operator[] 无法区分字段缺失和显式 null，这里遍历键名判断
     */
    bool has(const JsonVariantConst object, const char *key) {
        for (const JsonPairConst pair: object.as<JsonObjectConst>())
            if (pair.key() == key) return true;
        return false;
    }

    /**
     * 读取范围内的无符号整数 JSON 字段
     * @param object JSON 对象
     * @param key 字段名
     * @param value 接收整数的输出变量
     * @param maximum 可接受的最大值
     * @return 字段为非负整数且不超过上限时返回 true
     */
    bool uint(const JsonVariantConst object, const char *key, uint32_t &value, const uint32_t maximum) {
        const JsonVariantConst field = object[key];
        if (!field.is<double>()) return false;
        const double number = field.as<double>();
        if (!(number >= 0 && number <= maximum) || number != static_cast<uint32_t>(number)) return false;
        value = static_cast<uint32_t>(number);
        return true;
    }

    /**
     * 读取带范围约束的 JSON 数字字段
     * @param object JSON 对象
     * @param key 字段名
     * @param value 接收数字的输出变量
     * @param minimum 可接受的最小值
     * @param maximum 可接受的最大值
     * @param allow_fractional 是否接受小数
     * @return 字段为指定范围内的数字时返回 true
     */
    bool number(const JsonVariantConst object, const char *key, double &value, const double minimum,
                const double maximum, const bool allow_fractional) {
        const JsonVariantConst field = object[key];
        if (!field.is<double>()) return false;
        const double number = field.as<double>();
        if (!(number >= minimum && number <= maximum)) return false;
        if (!allow_fractional && number != static_cast<int32_t>(number)) return false;
        value = number;
        return true;
    }

    /**
     * 按指定小数位四舍五入，配合 ArduinoJson 的最短表示保留原始精度
     * @param value 原始读数
     * @param digits 保留的小数位数，支持 1 和 2
     * @return 舍入后的数值
     */
    double round(const double value, const int digits) {
        const double scale = digits >= 2 ? 100.0 : 10.0;
        return ::round(value * scale) / scale;
    }

    /**
     * 生成包含 ok 和 msg 字段的标准 JSON 响应
     * @param ok 操作是否成功
     * @param message 响应消息
     * @return 完整 JSON 对象
     */
    String message(const bool ok, const char *message) {
        JsonDocument doc;
        doc["ok"] = ok;
        doc["msg"] = message ? message : "";
        String out;
        serializeJson(doc, out);
        return out;
    }

    /**
     * 序列化 JSON 文档并覆盖写入目标字符串，保留已有容量
     * @param doc 待序列化的文档
     * @param out 接收 JSON 文本的字符串
     * @return 写入完整且文档未溢出时返回 true
     */
    bool write(const JsonDocument &doc, String &out) {
        out.clear();
        JsonStringWriter writer{out};
        return serializeJson(doc, writer) == out.length() && !doc.overflowed();
    }
}

#endif
