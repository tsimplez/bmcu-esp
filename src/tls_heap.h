#pragma once

#if defined(ARDUINO_ARCH_ESP32)

#include <esp_heap_caps.h>

// HA 和 OTA 的 TLS 握手都需要两块连续的收发缓冲及证书解析空间
struct TlsHeap {
    // 内部堆统计快照
    multi_heap_info_t info{};

    /**
     * 读取内部堆统计
     * 使用一次 heap_caps_get_info 获取 TLS 预检所需的空闲总量和最大连续块
     */
    TlsHeap() { heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

    /**
     * 检查内部堆是否足以启动一次 TLS 握手
     * @return 空闲总量和最大连续块均达到预检门槛时返回 true
     */
    [[nodiscard]] bool ready() const {
        return info.total_free_bytes >= 48u * 1024u && info.largest_free_block >= 24u * 1024u;
    }
};

#endif
