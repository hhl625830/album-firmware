/**
 * app_core.h — 内核组件唯一公开入口（开发文档 §1.2）
 *
 * 允许依赖：仅 ESP-IDF 基础。任何业务域都不得被 app_core 反向依赖。
 * app_main 只调 init/start；组件之间只经 app_event 通信、经 app_state 读快照。
 */
#pragma once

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

#ifdef __cplusplus
}
#endif
