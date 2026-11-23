/**
 * app_display.h — 屏幕输出（开发文档 §1.2）
 *
 * 只做渲染：数据来自 app_ui_model 快照，网络/查询/解码一律不在此发生。
 * 状态表达的完备载体是「屏幕图标 + 大字」；板载 WS2812 单灯（GPIO37）只做辅助，
 * 由 display_set_status() 同源驱动，颜色不作为唯一载体，灯灭了不丢任何状态语义。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "app_state.h"
#include "disp_policy.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    STATUS_ICON_NET = 0,
    STATUS_ICON_MIC,
    STATUS_ICON_CACHE,
    STATUS_ICON_SD,
    STATUS_ICON_OTA
} app_status_icon_t;

app_err_t display_init(void);

/**
 * 单步推进：拉 ui_model 快照 + 运行态 → 解析渲染计划 → 有变化才重绘。
 *
 * 由 display 任务（CPU1 / prio18 / 33ms）驱动。单独暴露成函数是为了：
 *   1. 面板未接入时也能在自检里「预演」此刻该画什么（见 display_frame_now）；
 *   2. 断言不需要屏幕（策略在 disp_policy，纯函数）。
 * 返回 void：渲染循环里返回错误只会逼出「忘了判返回」，拉不到快照就保持上一帧。
 */
void display_tick(void);

/** 取当前渲染计划（最近一次 tick 的结果）。面板未就绪时也有效，供自检与遥测 */
app_err_t display_frame_now(disp_frame_t *out);

app_err_t display_show_scene(app_scene_id_t scene);
app_err_t display_set_status(app_status_icon_t icon, const char *text);

/* 辅助灯开关：夜间/隐私场景可整灯关闭，屏幕状态不受影响 */
app_err_t display_set_led_enabled(bool enabled);

/**
 * LVGL 内存池用量（诊断用）。
 *
 * 为什么要暴露它：LVGL 用的是内置定长池（CONFIG_LV_MEM_SIZE），池满时
 * `lv_label_set_text` 只是**静默失败**——对象照建、矩形照画，屏上表现是
 * 「有框没字」。这种症状会被误判成字库缺字或字体没加载，实际是内存问题。
 * 所以把这个数做成可查询的，排查时先看它，别先怀疑字库。
 *
 * 写入形如 "lvgl mem total=65536 used=61000 free=4536 frag=12% max_used=62000"。
 */
void display_mem_report(char *out, size_t cap);

#ifdef __cplusplus
}
#endif

