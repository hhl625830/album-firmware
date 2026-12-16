/**
 * stubs/esp_timer.h — host 单测用的 esp_timer 接口替身
 *
 * 仅声明产品代码（app_wifisetup.c）用到的 4 个函数与 create 参数结构；
 * 实现由各测试文件提供（t_wifisetup.c 里是「假时钟 + 手动触发」）。
 * 结构字段只保留 designated initializer 里出现的那些，顺序无关。
 */
#pragma once

#include <stdint.h>

#include "esp_err.h"

typedef struct esp_timer *esp_timer_handle_t;
typedef void (*esp_timer_cb_t)(void *arg);

typedef struct {
    esp_timer_cb_t callback;
    void          *arg;
    const char    *name;
} esp_timer_create_args_t;

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us);
esp_err_t esp_timer_stop(esp_timer_handle_t t);
int64_t   esp_timer_get_time(void);
