#pragma once

#include <stddef.h>
#include <string.h>

/**
 * 安全复制字符串到固定缓冲区
 * @param dst 目标缓冲区
 * @param cap 目标容量
 * @param src 源字符串
 * 按容量截断并保证以 NUL 结尾，源指针为空时写入空串
 */
static void copy_str(char *dst, const size_t cap, const char *src) {
    if (cap == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}
