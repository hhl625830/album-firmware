/**
 * app_core.h — 内核组件唯一公开入口（开发文档 §1.2）
 *
 * 允许依赖：仅 ESP-IDF 基础。任何业务域都不得被 app_core 反向依赖。
 * app_main 只调 init/start；组件之间只经 app_event 通信、经 app_state 读快照。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_buf.h"
#include "app_err.h"
#include "app_cand.h"
#include "app_event.h"
#include "app_log.h"
#include "app_ref.h"
#include "app_state.h"
#include "app_task.h"
#include "keypad.h"
#include "ui_geom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 建队列、清状态、写入 fw_version / reset_reason；失败即整机不可用。
 *
 * 同时把 320KiB 语音录音缓冲一次取好（app_buf_init）：P0-10 要求「录音不落盘、
 * 只存 PSRAM」，而运行期再分配会让「用户说完话」这一瞬间成为分配失败的时机。
 * 缓冲失败**只降级不阻断**（见 app_buf.h），所以它的返回码不在这里向上抛。 */
app_err_t app_core_init(void);

/* 启动事件分发任务（任务表 APP_TASK_EVT：核 1 / 优先级 15 / 栈 4096），之后才允许投递事件 */
app_err_t app_core_start(void);

uint32_t app_core_uptime_ms(void);

/** 复位原因字符串（poweron/panic/task_wdt/...），与 core_ready 日志同源。
 *  装配层 boot 行用它把「固件身份 + 本次为何启动」放在同一帧。 */
const char *app_core_reset_reason(void);

/**
 * 本地小时（0-23）。系统时间由 SNTP 同步，未同步（年份 < 2024）返回 false。
 * 时区在 app_core_init 里设为 UTC+8；这里只读 libc，不依赖 app_net。
 */
bool app_core_local_hour(uint8_t *hour);

/**
 * 喂入一次板级按键电平变化。装配层（app_main）把 BSP 的 ADC 按键回调转到这里，
 * app_core 再交给 app_key 生成手势事件；app_core 本身不依赖任何 BSP 组件。
 */
void app_core_key_feed(app_key_id_t id, bool down);

/** 记录一次用户输入（触摸/按键），供熄屏唤醒锁使用。 */
void app_core_note_user_input(void);
uint32_t app_core_last_input_ms(void);

#ifdef __cplusplus
}
#endif
