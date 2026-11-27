#include "t.h"
#include "night_policy.h"

static night_input_t input(uint32_t now_ms, float lux, uint8_t hour)
{
    night_input_t in = {
        .now_ms = now_ms,
        .lux = lux,
        .hour = hour,
        .time_valid = true,
        .last_wake_ms = 0,
        .wake_valid = false,
        .busy = false,
    };
    return in;
}

static void feed(night_policy_t *p, night_output_t *out,
                 uint32_t now_ms, float lux, uint8_t hour)
{
    night_input_t in = input(now_ms, lux, hour);
    *out = night_policy_update(p, &in);
}

int main(void)
{
    night_policy_t p;
    night_output_t o;
    night_input_t in;

    t_begin("night_policy");

    /* 时间窗边界 */
    t_true(night_policy_in_window(21) == false, "window_21");
    t_true(night_policy_in_window(22) == true, "window_22");
    t_true(night_policy_in_window(23) == true, "window_23");
    t_true(night_policy_in_window(0) == true, "window_00");
    t_true(night_policy_in_window(5) == true, "window_05");
    t_true(night_policy_in_window(6) == false, "window_06");

    /* 夜间基线：无照度、无唤醒锁 → 熄屏关灯 */
    night_policy_init(&p);
    feed(&p, &o, 1000, -1.0f, 22);
    t_true(o.night, "base_night_flag");
    t_eq_int(o.backlight_pct, 0, "base_night_off");
    t_true(o.led_off, "base_night_led_off");

    /* 时间无效时不得凭空熄屏 */
    night_policy_init(&p);
    in = input(1000, -1.0f, 23);
    in.time_valid = false;
    o = night_policy_update(&p, &in);
    t_true(!o.night, "invalid_time_no_night");
    t_eq_int(o.backlight_pct, 100, "invalid_time_full");

    /* 白天不熄屏 */
    night_policy_init(&p);
    feed(&p, &o, 1000, 200.0f, 12);
    t_eq_int(o.backlight_pct, 100, "daytime_full");

    /* 夜间开灯：亮持续 5s 才解除，4.9s 不解除 */
    night_policy_init(&p);
    feed(&p, &o, 1000, 100.0f, 22);
    t_eq_int(o.backlight_pct, 0, "bright_pending_0");
    feed(&p, &o, 5900, 100.0f, 22);
    t_eq_int(o.backlight_pct, 0, "bright_pending_4900ms");
    feed(&p, &o, 6000, 100.0f, 22);
    t_eq_int(o.backlight_pct, 100, "bright_release_5000ms");
    t_true(!o.led_off, "bright_release_led_on");

    /* 白天拉帘：暗持续 30s 才熄屏，29.9s 不熄屏 */
    night_policy_init(&p);
    feed(&p, &o, 1000, 5.0f, 12);
    t_eq_int(o.backlight_pct, 100, "dark_pending_0");
    feed(&p, &o, 30900, 5.0f, 12);
    t_eq_int(o.backlight_pct, 100, "dark_pending_29900ms");
    feed(&p, &o, 31000, 5.0f, 12);
    t_eq_int(o.backlight_pct, 0, "dark_enter_30000ms");
    t_true(o.night, "dark_enter_flag");

    /* 中间亮度不翻转：20 lux 既不算暗也不算亮，取消待定 */
    night_policy_init(&p);
    feed(&p, &o, 1000, 100.0f, 12);
    feed(&p, &o, 2000, 20.0f, 12);
    feed(&p, &o, 8000, 100.0f, 12);
    t_eq_int(o.backlight_pct, 100, "mid_lux_no_false_dark");

    /* 已确认暗态后转亮，仍需 5s 迟滞；中间区不累计亮计时 */
    night_policy_init(&p);
    feed(&p, &o, 1000, 5.0f, 22);
    feed(&p, &o, 31000, 5.0f, 22);
    t_eq_int(o.backlight_pct, 0, "dark_confirmed");
    feed(&p, &o, 32000, 20.0f, 22);
    feed(&p, &o, 33000, 100.0f, 22);
    feed(&p, &o, 37000, 100.0f, 22);
    t_eq_int(o.backlight_pct, 0, "dark_to_bright_pending");
    feed(&p, &o, 38000, 100.0f, 22);
    t_eq_int(o.backlight_pct, 100, "dark_to_bright_released");

    /* 唤醒锁：夜间触摸后 5 分钟低亮，到期熄屏 */
    night_policy_init(&p);
    in = input(1000, -1.0f, 23);
    in.wake_valid = true;
    in.last_wake_ms = 500;
    o = night_policy_update(&p, &in);
    t_eq_int(o.backlight_pct, 25, "wake_lock_dim");
    t_true(o.led_off, "wake_lock_led_off");
    in.now_ms = 500 + 5U * 60U * 1000U - 1U;
    o = night_policy_update(&p, &in);
    t_eq_int(o.backlight_pct, 25, "wake_lock_before_expire");
    in.now_ms = 500 + 5U * 60U * 1000U;
    o = night_policy_update(&p, &in);
    t_eq_int(o.backlight_pct, 0, "wake_lock_expired");

    /* 业务禁熄屏：配网/OTA/配对/新照提示期间保持全亮 */
    night_policy_init(&p);
    in = input(1000, -1.0f, 23);
    in.busy = true;
    o = night_policy_update(&p, &in);
    t_true(o.night, "busy_night_flag_kept");
    t_eq_int(o.backlight_pct, 100, "busy_full");
    t_true(!o.led_off, "busy_led_on");

    /* 单调时钟回绕：uint32 减法仍应得到正确剩余时长 */
    night_policy_init(&p);
    in = input(0xFFFFFFF0U, -1.0f, 23);
    in.wake_valid = true;
    in.last_wake_ms = 0xFFFFFFF0U - 1000U;
    o = night_policy_update(&p, &in);
    t_eq_int(o.backlight_pct, 25, "wrap_wake_dim");

    /* 空指针不得崩 */
    night_policy_init(NULL);
    o = night_policy_update(NULL, NULL);
    t_eq_int(o.backlight_pct, 100, "null_safe_full");

    return t_summary();
}
