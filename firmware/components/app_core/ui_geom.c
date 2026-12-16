/**
 * ui_geom.c — 角标 / 横条几何实现
 *
 * 全是算术：不读屏幕、不查表、不分配。屏幕尺寸由调用方传入，
 * 真机上 display 与 touch 必须传同一对值（800×480 见 cand_layout.h 的 CAND_PANEL_*）。
 */
#include "ui_geom.h"

static cand_rect_t rect_of(int16_t x, int16_t y, int16_t w, int16_t h)
{
    cand_rect_t r;
    r.x = x;
    r.y = y;
    /* 越界一律收敛到 0：负宽高会让下游的 <x+w 判断永远为假（或永远为真），
     * 两种都比「这块不可点」更难查 */
    r.w = (w > 0) ? w : 0;
    r.h = (h > 0) ? h : 0;
    return r;
}

cand_rect_t ui_mic_badge_rect(int16_t screen_w, int16_t screen_h)
{
    /* 麦克风按钮位于 Wi-Fi 角标下方；两者都必须完整落在屏内。 */
    if (screen_w < (int16_t)(UI_MIC_BADGE_SIZE + 2 * UI_EDGE_MARGIN) ||
        screen_h < (int16_t)(UI_WIFI_BADGE_SIZE + UI_MIC_BADGE_SIZE +
                             3 * UI_EDGE_MARGIN)) {
        return rect_of(0, 0, 0, 0);
    }
    return rect_of((int16_t)(screen_w - UI_EDGE_MARGIN - UI_MIC_BADGE_SIZE),
                   (int16_t)(UI_EDGE_MARGIN + UI_WIFI_BADGE_SIZE + UI_EDGE_MARGIN),
                   UI_MIC_BADGE_SIZE,
                   UI_MIC_BADGE_SIZE);
}

cand_rect_t ui_wifi_badge_rect(int16_t screen_w, int16_t screen_h)
{
    /* 屏幕右侧纵向堆叠：Wi-Fi 在上，麦克风在下；两者右边缘齐平，都贴右边距。
     * 不再按中心对齐 —— 44 的方块夹在 64 的麦克风中心里会内缩 10px，
     * 看起来像"没贴右上角"（用户 2026-12-14 反馈）。 */
    if (screen_w < (int16_t)(UI_MIC_BADGE_SIZE + 2 * UI_EDGE_MARGIN) ||
        screen_h < (int16_t)(UI_WIFI_BADGE_SIZE + UI_EDGE_MARGIN)) {
        return rect_of(0, 0, 0, 0);
    }

    const int16_t x = (int16_t)(screen_w - UI_EDGE_MARGIN - UI_WIFI_BADGE_SIZE);
    return rect_of(x, UI_EDGE_MARGIN, UI_WIFI_BADGE_SIZE, UI_WIFI_BADGE_SIZE);
}

cand_rect_t ui_wifi_back_rect(int16_t screen_w, int16_t screen_h)
{
    /* 位置直接取 Wi-Fi 角标：覆盖页隐藏的是角标图形，不是这块触摸区域。
     * 角标自己的小屏作废判据这里一并继承，不会在同一个角上出现
     * 「角标不可点、返回却可点」两套尺寸口径。 */
    const cand_rect_t badge = ui_wifi_badge_rect(screen_w, screen_h);
    if (badge.w <= 0 || badge.h <= 0) {
        return rect_of(0, 0, 0, 0);
    }
    return rect_of(badge.x, UI_EDGE_MARGIN, UI_WIFI_BADGE_SIZE, UI_WIFI_BADGE_SIZE);
}

cand_rect_t ui_wifi_retry_rect(int16_t screen_w, int16_t screen_h)
{
    if (screen_w < (int16_t)(UI_WIFI_RETRY_W + 2 * UI_EDGE_MARGIN) ||
        screen_h < (int16_t)(UI_WIFI_RETRY_Y + UI_WIFI_RETRY_H + UI_EDGE_MARGIN)) {
        return rect_of(0, 0, 0, 0);
    }
    return rect_of((int16_t)((screen_w - UI_WIFI_RETRY_W) / 2),
                   UI_WIFI_RETRY_Y, UI_WIFI_RETRY_W, UI_WIFI_RETRY_H);
}

bool ui_wifi_retry_hit(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y)
{
    const cand_rect_t r = ui_wifi_retry_rect(screen_w, screen_h);
    return ui_rect_hit(&r, x, y);
}

cand_rect_t ui_hint_bar_rect(int16_t screen_w, int16_t screen_h)
{
    if (screen_h < (int16_t)(UI_HINT_BAR_H + 2 * UI_EDGE_MARGIN)) {
        return rect_of(0, 0, 0, 0);
    }
    /* 与角标共处一站：左留白 + 横条 + 空隙 + 角标 + 右留白 = 屏宽 */
    const int16_t w = (int16_t)(screen_w - (UI_MIC_BADGE_SIZE + 3 * UI_EDGE_MARGIN));
    if (w <= 0) {
        return rect_of(0, 0, 0, 0);
    }
    return rect_of(UI_EDGE_MARGIN, UI_EDGE_MARGIN, w, UI_HINT_BAR_H);
}

bool ui_rect_hit(const cand_rect_t *r, int16_t x, int16_t y)
{
    if (r == NULL || r->w <= 0 || r->h <= 0) {
        return false;
    }
    /* 先排除负坐标：x/y 为负时半开区间判断虽然也对，但显式挡掉能让
     * 「触摸驱动给出 (-1,-1) 表示无触摸」这类上游约定不必依赖算术巧合 */
    if (x < 0 || y < 0) {
        return false;
    }
    return x >= r->x && x < (int16_t)(r->x + r->w) &&
           y >= r->y && y < (int16_t)(r->y + r->h);
}

bool ui_wifi_back_hit(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y)
{
    const cand_rect_t r = ui_wifi_back_rect(screen_w, screen_h);
    return ui_rect_hit(&r, x, y);
}

cand_rect_t ui_confirm_panel_rect(int16_t screen_w, int16_t screen_h)
{
    /* 面板 + 四周留白必须装得下，否则整块作废：一个贴边到屏幕外的弹窗，
     * 按钮会被切掉一半，而用户仍然能点到底下那个「不可撤销」的位置 */
    if (screen_w < (int16_t)(UI_CONFIRM_W + 2 * UI_EDGE_MARGIN) ||
        screen_h < (int16_t)(UI_CONFIRM_H + 2 * UI_EDGE_MARGIN)) {
        return rect_of(0, 0, 0, 0);
    }
    return rect_of((int16_t)((screen_w - UI_CONFIRM_W) / 2),
                   (int16_t)((screen_h - UI_CONFIRM_H) / 2),
                   UI_CONFIRM_W,
                   UI_CONFIRM_H);
}

cand_rect_t ui_confirm_btn_rect(int16_t screen_w, int16_t screen_h, ui_confirm_hit_t which)
{
    if (which != UI_CONFIRM_HIT_CANCEL && which != UI_CONFIRM_HIT_OK) {
        return rect_of(0, 0, 0, 0);
    }
    const cand_rect_t p = ui_confirm_panel_rect(screen_w, screen_h);
    if (p.w <= 0 || p.h <= 0) {
        return rect_of(0, 0, 0, 0);
    }

    /* 一排两键在面板内水平居中；y 贴面板底部减去内边距 */
    const int16_t total = (int16_t)(2 * UI_CONFIRM_BTN_W + UI_CONFIRM_BTN_GAP);
    const int16_t x0    = (int16_t)(p.x + (p.w - total) / 2);
    const int16_t y     = (int16_t)(p.y + p.h - UI_CONFIRM_BTN_PAD - UI_CONFIRM_BTN_H);
    const int16_t x     = (which == UI_CONFIRM_HIT_CANCEL)
                              ? x0
                              : (int16_t)(x0 + UI_CONFIRM_BTN_W + UI_CONFIRM_BTN_GAP);
    return rect_of(x, y, UI_CONFIRM_BTN_W, UI_CONFIRM_BTN_H);
}

ui_confirm_hit_t ui_confirm_hit(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y)
{
    /* 先判取消：两键之间有 40px 空隙，半开区间本身不会同时命中，
     * 这里的顺序只是为了让「误触时更安全的那一个」先被检查 */
    const cand_rect_t cancel = ui_confirm_btn_rect(screen_w, screen_h, UI_CONFIRM_HIT_CANCEL);
    if (ui_rect_hit(&cancel, x, y)) {
        return UI_CONFIRM_HIT_CANCEL;
    }
    const cand_rect_t ok = ui_confirm_btn_rect(screen_w, screen_h, UI_CONFIRM_HIT_OK);
    if (ui_rect_hit(&ok, x, y)) {
        return UI_CONFIRM_HIT_OK;
    }
    return UI_CONFIRM_HIT_NONE;
}
