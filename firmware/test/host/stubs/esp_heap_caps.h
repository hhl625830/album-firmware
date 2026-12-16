/**
 * stubs/esp_heap_caps.h — host 单测用的 heap_caps 替身
 *
 * 产品代码在 host 上编译时只用到 heap_caps_calloc（Wi-Fi AP 固定表、扫描缓存）。
 * 替身实现直接用 calloc，忽略 caps；caps 常量只对齐名字，值不保证与 IDF 一致。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define MALLOC_CAP_SPIRAM   0x1u
#define MALLOC_CAP_8BIT     0x2u
#define MALLOC_CAP_INTERNAL 0x4u
#define MALLOC_CAP_DEFAULT  0x8u

void *heap_caps_calloc(size_t n, size_t size, uint32_t caps);
