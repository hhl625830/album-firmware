/**
 * app_console.h — 开发用串口控制台（UART0，仅调试构建）
 *
 * 为什么需要它：配网（M2）、配对码输入、后端地址这三件事现在都缺入口，
 * 而它们恰好是「把设备联到云端」的全部前置条件。没有控制台，每换一次 Wi-Fi
 * 或每换一次后端地址都得改代码重新烧一版 —— 这会让人把时间花在等待编译上。
 *
 * 它**不是**产品功能：正式固件应关掉 `CONFIG_APP_DEV_CONSOLE`。
 * 关掉后 console_init() 返回 APP_ERR_NOT_SUPPORTED，装配阶段只留一条 degraded 日志。
 *
 * 任务归属说明：REPL 任务由 esp_console 端口自己创建（`esp_console_new_repl_uart`），
 * 与 esp_lvgl_port 的 taskLVGL 同属「端口自带、任务表管不到」的一类。做法相同：
 * 把表的语义（核 / 优先级 / 栈）作为参数喂给端口，不让它用默认值。
 */
#pragma once

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

app_err_t console_init(void);

#ifdef __cplusplus
}
#endif
