/**
 * slideshow.c — 见 slideshow.h。纯策略：副作用（调 photo_show / 取 playlist 下一张）
 * 由调用方在返回 SLIDESHOW_ADVANCE 时执行，本文件不产生命令、不 ack。
 */
#include "slideshow.h"

uint32_t slideshow_effective_interval(uint32_t cloud_interval_ms)
{
    if (cloud_interval_ms == 0U) {
        return SLIDESHOW_INTERVAL_MS;
    }
    if (cloud_interval_ms < SLIDESHOW_MIN_MS) {
        return SLIDESHOW_MIN_MS;
    }
    if (cloud_interval_ms > SLIDESHOW_MAX_MS) {
        return SLIDESHOW_MAX_MS;
    }
    return cloud_interval_ms;
}

void slideshow_init(slideshow_t *s, uint32_t interval_ms)
{
    if (s == NULL) {
        return;
    }
    s->interval_ms = slideshow_effective_interval(interval_ms);
    s->last_advance_ms = 0U;
    s->last_user_ms = 0U;
    s->started = false;
}

slideshow_action_t slideshow_update(slideshow_t *s, uint32_t now_ms,
                                    bool user_action, bool quiet, bool busy)
{
    if (s == NULL) {
        return SLIDESHOW_HOLD_BUSY;
    }
    if (s->interval_ms == 0U) {
        s->interval_ms = SLIDESHOW_INTERVAL_MS;
    }
    if (!s->started) {
        s->started = true;
        s->last_advance_ms = now_ms;
        s->last_user_ms = now_ms;
    }

    /* 手动操作最先判：即便同时处于免打扰，也要记下时间戳，
     * 这样退出免打扰后不会立刻「补一张」把用户刚选的画面对掉。 */
    if (user_action) {
        s->last_user_ms = now_ms;
        s->last_advance_ms = now_ms;
        return SLIDESHOW_HOLD_MANUAL;
    }
    if (busy) {
        /* 操作中：节拍重置。配对 / OTA 结束前不许自动换图，结束后重新开始计时 */
        s->last_advance_ms = now_ms;
        return SLIDESHOW_HOLD_BUSY;
    }
    if (quiet) {
        /* 免打扰只抑制提示与自动换图；已缓存内容仍可被用户翻页，不切场景 */
        s->last_advance_ms = now_ms;
        return SLIDESHOW_HOLD_QUIET;
    }

    const uint32_t base = (s->last_user_ms > s->last_advance_ms)
                              ? s->last_user_ms : s->last_advance_ms;
    const uint32_t elapsed = (now_ms >= base) ? (now_ms - base) : 0U;
    if (elapsed < s->interval_ms) {
        return SLIDESHOW_WAIT;
    }
    s->last_advance_ms = now_ms;
    return SLIDESHOW_ADVANCE;
}

uint32_t slideshow_ms_to_next(const slideshow_t *s, uint32_t now_ms)
{
    if (s == NULL || !s->started || s->interval_ms == 0U) {
        return 0U;
    }
    const uint32_t base = (s->last_user_ms > s->last_advance_ms)
                              ? s->last_user_ms : s->last_advance_ms;
    if (now_ms < base) {
        return s->interval_ms;
    }
    const uint32_t elapsed = now_ms - base;
    return (elapsed >= s->interval_ms) ? 0U : (s->interval_ms - elapsed);
}
