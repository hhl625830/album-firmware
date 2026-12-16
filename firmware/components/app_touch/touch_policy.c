/**
 * touch_policy.c — 坐标到动作的判据实现
 *
 * 纯算术：不读面板、不发事件。命中用 cand_strip_hit（display 画条用的是同一份几何），
 * 所以「画在哪儿」和「点到哪儿」不可能错位。
 */
#include "touch_policy.h"

#include "ui_geom.h"

static touch_action_t mk(touch_act_t act)
{
    touch_action_t a;
    a.act = act;
    a.index = 0;
    return a;
}

touch_action_t touch_policy_tap(const cand_strip_t *strip, bool selecting,
                                int16_t x, int16_t y)
{
    /* 没有候选（0 或 1 张）：既没有可挑也没有可召回的，一律不响应 */
    if (strip == NULL || !strip->visible) {
        return mk(TOUCH_ACT_NONE);
    }

    if (!selecting) {
        /* 观看态：条子不在屏上，这个坐标就是照片 → 召回上一轮候选。
         * 不回 NONE 的理由见 touch_policy.h：没有召回入口，想改挑就只能重说一遍话。 */
        return mk(TOUCH_ACT_RECALL);
    }

    const int idx = cand_strip_hit(strip, x, y);
    if (idx < 0) {
        /* 选择态下点照片区不做动作：此时用户是在看候选，误触不该让整条消失 */
        return mk(TOUCH_ACT_NONE);
    }
    touch_action_t a;
    a.act = TOUCH_ACT_SELECT;
    /* 命中返回的已是总下标：这里若再叠加 page*PER_PAGE，就会变成
     * 「第二页点第 1 格，出来第 6 张」—— 这是最容易犯且最难查的一处。 */
    a.index = (uint8_t)idx;
    return a;
}

touch_action_t touch_policy_swipe(const cand_strip_t *strip, bool selecting,
                                  int16_t x0, int16_t y0,
                                  int16_t x1, int16_t y1)
{
    /* 观看态不翻：相框被随手一滑换掉照片，是「我只是想擦一下屏幕」最坏的后果 */
    if (!selecting) {
        return mk(TOUCH_ACT_NONE);
    }
    if (strip == NULL || !strip->visible || strip->pages <= 1U) {
        return mk(TOUCH_ACT_NONE); /* 没有条或只有一页：翻不动就别发动作 */
    }

    /* 起点在候选条上：那是点选区。用户想点第 3 格结果手指滑了一下，
     * 不该把整个条子翻走。 */
    if (y0 >= strip->strip_y && y0 < (int16_t)(strip->strip_y + strip->cell_h)) {
        return mk(TOUCH_ACT_NONE);
    }

    const int32_t dx = (int32_t)x1 - (int32_t)x0;
    const int32_t dy = (int32_t)y1 - (int32_t)y0;
    const int32_t adx = (dx < 0) ? -dx : dx;
    const int32_t ady = (dy < 0) ? -dy : dy;

    if (adx < CAND_SWIPE_MIN_PX) {
        return mk(TOUCH_ACT_NONE); /* 太短：手指抖动 */
    }
    /* 竖直分量超过水平的一半就不算翻页：斜着划过去多半是想点别的东西。
     * 用 2*ady > adx 而不是 ady > adx，避免 45° 附近来回跳。 */
    if (2 * ady > adx) {
        return mk(TOUCH_ACT_NONE);
    }

    return mk((dx < 0) ? TOUCH_ACT_PAGE_NEXT : TOUCH_ACT_PAGE_PREV);
}

bool touch_policy_mic_badge(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y)
{
    const cand_rect_t r = ui_mic_badge_rect(screen_w, screen_h);
    return ui_rect_hit(&r, x, y);
}

touch_wifi_action_t touch_policy_wifi_badge(int16_t screen_w, int16_t screen_h,
                                            int16_t x, int16_t y,
                                            bool paired)
{
    const cand_rect_t r = ui_wifi_badge_rect(screen_w, screen_h);
    if (!ui_rect_hit(&r, x, y)) {
        return TOUCH_WIFI_NONE;
    }
    /* 未绑定：只回原配网引导；扫描入口只对已绑定设备开放。 */
    if (!paired) {
        return TOUCH_WIFI_PROV_HINT;
    }
    return TOUCH_WIFI_OPEN;
}

bool touch_policy_wifi_back(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y)
{
    /* 场景闸门在 app_touch（用 app_scene_is_wifi_overlay）；这里只判坐标，
     * 几何与显示共用 ui_wifi_back_rect()，不另写一套 800-12-44。 */
    return ui_wifi_back_hit(screen_w, screen_h, x, y);
}

bool touch_policy_wifi_retry(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y)
{
    /* 场景闸门在 app_touch（app_scene_is_wifi_scan）；这里只判坐标，
     * 几何与显示共用 ui_wifi_retry_rect()。 */
    return ui_wifi_retry_hit(screen_w, screen_h, x, y);
}

int16_t touch_policy_wifi_list_row(int16_t screen_w, int16_t screen_h,
                                   int16_t x, int16_t y)
{
    if (screen_w != 800 || screen_h != 480) {
        return -1;
    }
    if (x < 12 || x >= 788 || y < 124) {
        return -1;
    }
    const int16_t row = (int16_t)((y - 124) / 28);
    if (row < 0 || row >= 12) {
        return -1;
    }
    return row;
}

touch_hold_t touch_policy_hold(uint32_t hold_ms,
                               int16_t x0, int16_t y0,
                               int16_t x1, int16_t y1)
{
    const int32_t dx = (int32_t)x1 - (int32_t)x0;
    const int32_t dy = (int32_t)y1 - (int32_t)y0;
    const int32_t adx = (dx < 0) ? -dx : dx;
    const int32_t ady = (dy < 0) ? -dy : dy;

    /* 位移判定优先于时长：手指已经移开就不该在移开的那一帧突然弹出解绑框 */
    if (adx > TOUCH_HOLD_SLOP_PX || ady > TOUCH_HOLD_SLOP_PX) {
        return TOUCH_HOLD_NONE;
    }
    if (hold_ms >= TOUCH_HOLD_FIRE_MS) {
        return TOUCH_HOLD_FIRE;
    }
    if (hold_ms >= TOUCH_HOLD_HINT_MS) {
        return TOUCH_HOLD_HINT;
    }
    return TOUCH_HOLD_NONE;
}

uint8_t touch_policy_confirm(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y)
{
    return (uint8_t)ui_confirm_hit(screen_w, screen_h, x, y);
}

int swipe_to_browse(int16_t dx, int16_t dy, bool selecting)
{
    /* 选择态：左右滑归候选条翻页（touch_policy_swipe）。两条判据同时成立的话，
     * 用户一次滑动会既翻页又换照片 —— 屏上内容连着变两次，看起来像卡了。 */
    if (selecting) {
        return -1;
    }

    /* 用 int32 再做绝对值和比较：int16 的 -(-32768) 会溢出 */
    const int32_t adx = (dx < 0) ? -(int32_t)dx : (int32_t)dx;
    const int32_t ady = (dy < 0) ? -(int32_t)dy : (int32_t)dy;

    if (adx < (int32_t)BROWSE_SWIPE_MIN_PX) {
        return -1; /* 太短：手指抖动，不是翻照片 */
    }
    /* 与翻页判据同一个比例（2*|dy| 与 |dx| 比，而不是 |dy| 与 |dx| 比）：
     * 45° 附近来回跳的边界上不会出现「有时翻有时不翻」。 */
    if (2 * ady > adx) {
        return -1; /* 明显偏竖直：这张屏幕上没有竖向浏览，别抢 */
    }

    /* 内容向左走 = 看更旧的一张：左滑（dx<0）→ 下一张 */
    return (dx < 0) ? (int)APP_BROWSE_DIR_NEXT : (int)APP_BROWSE_DIR_PREV;
}
