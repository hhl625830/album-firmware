/**
 * app_touch.h — GT1151 触摸面板（开发文档 §1.2）
 *
 * 触摸是显示链路的从属资源：本组件把面板拉起来，并自己注册一个 LVGL indev
 * （**必须**在 app_display 之后初始化 —— indev 要挂在 lvgl_port 建出来的 display 上）。
 *
 * 坐标不走事件总线：它随 LVGL 的采样定时器流动，语义（选中第几张、翻哪一页）
 * 由 touch_policy 判，副作用（发 EV_UI_SELECT / 改页码）才进总线。
 */
#pragma once

#include <stdint.h>

#include "app_err.h"
#include "esp_lcd_touch.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 面板 + indev 一起就绪。失败不影响显示：屏仍能画，只是没人能点 */
app_err_t touch_init(void);

/* 面板未就绪时返回 NULL */
esp_lcd_touch_handle_t touch_get_handle(void);

/**
 * 一次手势的入口：**一对**坐标（按下点 → 抬起点），面板像素。
 *
 * 为什么是一对而不是两个入口（tap / swipe）：点选与翻页的差别只在位移，
 * 而位移要两个点才算得出。由调用方在抬起时一次性给出两端，判据就能留在
 * touch_policy 里（纯逻辑，host 可断言），不必在回调里各写一份阈值。
 */
app_err_t touch_handle_gesture(int16_t x0, int16_t y0, int16_t x1, int16_t y1);

#ifdef __cplusplus
}
#endif
