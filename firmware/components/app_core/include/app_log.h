/**
 * app_log.h — 固定日志格式（开发文档 §2.3）
 *
 * 输出形如：I (12345) app_photo: event=decode_ok asset=01J9Z... ms=87
 * 便于遥测侧用 `event=` 与 `k=v` 直接解析，禁止自由文本日志。
 *
 * 禁止打印照片 URL、token、household_id 明文；需要定位时打印序号或 hash 前缀。
 */
#pragma once

#include "esp_log.h"

/* event 必须是字面量短标识（snake_case），后面只跟 k=v 字段 */
#define APP_LOGD(tag, event, fmt, ...) ESP_LOGD(tag, "event=" event " " fmt, ##__VA_ARGS__)
#define APP_LOGI(tag, event, fmt, ...) ESP_LOGI(tag, "event=" event " " fmt, ##__VA_ARGS__)
#define APP_LOGW(tag, event, fmt, ...) ESP_LOGW(tag, "event=" event " " fmt, ##__VA_ARGS__)
#define APP_LOGE(tag, event, fmt, ...) ESP_LOGE(tag, "event=" event " " fmt, ##__VA_ARGS__)
