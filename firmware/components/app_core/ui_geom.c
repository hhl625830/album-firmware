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
    /* 屏幕装不下「角标 + 两侧留白」时整块作废：宁可点不到，也不要画到屏幕外 */
    if (screen_w < (int16_t)(UI_MIC_BADGE_SIZE + 2 * UI_EDGE_MARGIN) ||
        screen_h < (int16_t)(UI_MIC_BADGE_SIZE + 2 * UI_EDGE_MARGIN)) {
        return rect_of(0, 0, 0, 0);
    }
    return rect_of((int16_t)(screen_w - UI_EDGE_MARGIN - UI_MIC_BADGE_SIZE),
                   UI_EDGE_MARGIN,
                   UI_MIC_BADGE_SIZE,
                   UI_MIC_BADGE_SIZE);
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
