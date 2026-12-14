/**
 * app_display_ui.h — 渲染计划的 LVGL 落地（app_display 内部头，不对外）
 *
 * 只做「把 disp_frame_t 变成控件状态」，不认识 esp_lcd、不认识事件总线、不认识任务。
 * 这样布局改动不会碰到驱动，驱动改动也不会碰到布局。
 */
#pragma once

#include <stdbool.h>

#include "disp_policy.h"
#include "photo_view.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 建整棵控件树并挂到默认屏上。必须在 LVGL 初始化（lvgl_port_init）之后调用。 */
void display_ui_create(void);

/**
 * 把一帧计划刷到控件上。
 *
 * title / text 单独传：`disp_frame_t` 只带「有没有字」的布尔，不带文字本身
 * （文字归 ui_model，唯一写者），渲染层不能自己去读 ui_model —— 否则屏上内容
 * 与「这一帧计划」不再是同一份输入的函数。
 *
 * px 是**已经解码好的像素**（photo_view_load / photo_view_thumb 的产物）：
 * 本层不做 IO、不做解码，它只回答「这块像素挂到哪个控件上」。px->photo 为 NULL
 * 且计划说 READY 时画的是「无法显示」—— 那是解码失败，不能退化成「正在加载」，
 * 否则用户会一直等。px->thumbs 里缺哪格就画哪格的空卡片，其余照常画。
 */
/* V1.9 T35：扫描列表视图（UI 瞬态）。由 app_display.c 从 ui_model 的 PSRAM 表
 * 拷一份传进来 —— 布局层不直接读 ui_model，保持「帧计划 + 显式入参」的边界。 */
#define UI_WIFI_LIST_MAX 12
typedef struct {
    char   ssid[33];
    int8_t rssi;
} ui_wifi_ap_t;

typedef struct {
    uint8_t       count;
    ui_wifi_ap_t  ap[UI_WIFI_LIST_MAX];
} ui_wifi_list_t;

void display_ui_apply(const disp_frame_t *f, const char *title, const char *text,
                      const photo_set_t *px, const ui_wifi_list_t *wifi);

#ifdef __cplusplus
}
#endif
