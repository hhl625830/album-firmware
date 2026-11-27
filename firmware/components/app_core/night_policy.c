#include "night_policy.h"

#include <stddef.h>

void night_policy_init(night_policy_t *p)
{
    if (p == NULL) {
        return;
    }
    p->state = NIGHT_LUX_UNKNOWN;
    p->started_ms = 0;
    p->pending = false;
}

bool night_policy_in_window(uint8_t hour)
{
    return hour >= 22U || hour < 6U;
}

static void lux_feed(night_policy_t *p, const night_input_t *in)
{
    if (in->lux < 0.0f) {
        p->pending = false;
        return;
    }

    const bool dark = in->lux <= NIGHT_DARK_LUX;
    const bool bright = in->lux >= NIGHT_BRIGHT_LUX;
    if (!dark && !bright) {
        /* 中间亮度：取消待定，保持已确认状态，避免临界值来回翻转 */
        p->pending = false;
        return;
    }

    const night_lux_state_t want = dark ? NIGHT_LUX_DARK : NIGHT_LUX_BRIGHT;
    if (want == p->state) {
        p->pending = false;
        return;
    }

    if (!p->pending) {
        p->pending = true;
        p->started_ms = in->now_ms;
        return;
    }

    const uint32_t hold = dark ? NIGHT_DARK_HOLD_MS : NIGHT_BRIGHT_HOLD_MS;
    if ((uint32_t)(in->now_ms - p->started_ms) >= hold) {
        p->state = want;
        p->pending = false;
        p->started_ms = in->now_ms;
    }
}

night_output_t night_policy_update(night_policy_t *p, const night_input_t *in)
{
    night_output_t out = {false, NIGHT_FULL_PCT, false};
    if (p == NULL || in == NULL) {
        return out;
    }

    lux_feed(p, in);

    /* 光感已确认时优先：夜间开灯可解除，白天拉帘可熄屏。
     * 未确认时回落到时间基线，保证夜间默认行为不依赖传感器。 */
    if (p->state == NIGHT_LUX_BRIGHT) {
        out.night = false;
    } else if (p->state == NIGHT_LUX_DARK) {
        out.night = true;
    } else {
        out.night = in->time_valid && night_policy_in_window(in->hour);
    }

    if (in->busy || !out.night) {
        return out;
    }

    out.led_off = true;
    if (in->wake_valid &&
        (uint32_t)(in->now_ms - in->last_wake_ms) < NIGHT_WAKE_HOLD_MS) {
        out.backlight_pct = NIGHT_DIM_PCT;
    } else {
        out.backlight_pct = 0U;
    }
    return out;
}
