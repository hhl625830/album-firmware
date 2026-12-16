/**
 * stubs/esp_err.h — host 单测用的最小 ESP-IDF 错误码替身
 *
 * 只给「产品源码在 host 上编译」提供类型与常量，不引入任何 ESP-IDF 实现。
 * 值对着 ESP-IDF 的定义抄（ESP_OK=0 / ESP_FAIL=-1 / 0x1xx），
 * 只对齐被 host 覆盖到的产品代码实际用到的几个。
 */
#pragma once

typedef int esp_err_t;

#define ESP_OK                 0
#define ESP_FAIL              -1
#define ESP_ERR_NO_MEM         0x101
#define ESP_ERR_INVALID_ARG    0x102
#define ESP_ERR_INVALID_STATE  0x103
#define ESP_ERR_INVALID_SIZE   0x104
#define ESP_ERR_NOT_FOUND      0x105
#define ESP_ERR_NOT_SUPPORTED  0x106
#define ESP_ERR_TIMEOUT        0x107
#define ESP_ERR_INVALID_RESPONSE 0x108
