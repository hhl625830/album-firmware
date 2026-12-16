/**
 * stubs/esp_log.h — host 单测用的日志宏替身
 *
 * app_log.h 的 APP_LOGx 展开成 ESP_LOGx。host 上不需要日志输出：
 * 定义为 no-op，参数不求值（因此不会因「只在日志里用到的变量」触发
 * -Wunused-but-set-variable 之类的差异——产品代码本身已按 IDF 编译通过）。
 */
#pragma once

/* 引用 tag 而不是完全丢弃：产品文件常见的 `static const char *TAG = "...";`
 * 在 -Wall -Wextra -Werror 下若从不被读到就会触发 unused-variable。 */
#define ESP_LOGE(tag, fmt, ...) ((void)(tag))
#define ESP_LOGW(tag, fmt, ...) ((void)(tag))
#define ESP_LOGI(tag, fmt, ...) ((void)(tag))
#define ESP_LOGD(tag, fmt, ...) ((void)(tag))
#define ESP_LOGV(tag, fmt, ...) ((void)(tag))
