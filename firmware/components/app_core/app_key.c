/**
 * app_key.c — 见 app_key.h。纯逻辑：不读 ADC、不读时钟、不分配、不阻塞。
 */
#include "app_key.h"

#include <string.h>

static void post_empty(app_key_states_t *st, app_event_id_t id, uint8_t v)
{
    if (st == NULL || st->sink == NULL) {
        return;
    }
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    if (v != 0U || id == EV_UI_UNBIND_HOLD) {
        ev.len = 1U;
        ev.p.raw[0] = v;
    }
    (void)st->sink(&ev, st->ctx);
}

static void post_action(app_key_states_t *st, app_key_id_t key, app_key_gesture_t g)
{
    if (st == NULL || st->sink == NULL) {
        return;
    }
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = EV_KEY_ACTION;
    ev.len = 2U;
    ev.p.raw[0] = (uint8_t)key;
    ev.p.raw[1] = (uint8_t)g;
    (void)st->sink(&ev, st->ctx);
}

app_key_id_t app_key_from_label(const char *label)
{
    if (label == NULL) {
        return APP_KEY_ID_MAX;
    }
    if (strcmp(label, "VOLUME_UP") == 0) {
        return APP_KEY_VOL_UP;
    }
    if (strcmp(label, "VOLUME_DOWN") == 0) {
        return APP_KEY_VOL_DOWN;
    }
    if (strcmp(label, "MODE") == 0) {
        return APP_KEY_MODE;
    }
    if (strcmp(label, "SET") == 0) {
        return APP_KEY_SET;
    }
    return APP_KEY_ID_MAX;
}

void app_key_init(app_key_states_t *st, app_key_sink_t sink, void *ctx)
{
    if (st == NULL) {
        return;
    }
    memset(st, 0, sizeof(*st));
    for (uint8_t i = 0; i < (uint8_t)APP_KEY_ID_MAX; i++) {
        st->key[i].id = (app_key_id_t)i;
    }
    st->sink = sink;
    st->ctx = ctx;
}

bool app_key_tick(app_key_states_t *st, uint32_t now_ms)
{
    if (st == NULL) {
        return false;
    }

    bool posted = false;
    const uint32_t now = now_ms;

    for (uint8_t i = 0; i < (uint8_t)APP_KEY_ID_MAX; i++) {
        app_key_one_t *k = &st->key[i];
        if (!k->down) {
            continue;
        }
        const uint32_t held = (uint32_t)(now - k->down_ms); /* 单调时钟，不回绕前提由调用方保证 */

        if (!k->hint_sent && held >= APP_KEY_HOLD_HINT_MS) {
            k->hint_sent = true;
            /* 只有 SET 长按进解绑确认链；其它键的「按住」没有屏上语义 */
            if (k->id == APP_KEY_SET) {
                post_empty(st, EV_UI_UNBIND_HOLD, 1U);
                posted = true;
            }
        }
        if (!k->long_fired && held >= APP_KEY_LONG_MS) {
            k->long_fired = true;
            posted = true;
            if (k->id == APP_KEY_SET) {
                /* 只请求弹窗，真正清数据要等 EV_UI_UNBIND_CHOICE(1) */
                post_empty(st, EV_UI_UNBIND_ASK, 0U);
            } else {
                /* MODE 长按 = 重配网；VOL 长按 = 连续音量导航，手势一并发给消费方 */
                post_action(st, k->id, APP_KEY_GESTURE_LONG);
            }
        }
    }
    return posted;
}

void app_key_feed(app_key_states_t *st, app_key_id_t key, bool down, uint32_t now_ms)
{
    if (st == NULL || key < 0 || key >= APP_KEY_ID_MAX) {
        return;
    }
    app_key_one_t *k = &st->key[(uint8_t)key];

    if (down) {
        if (k->down) {
            return; /* 重复按下（按键抖动）不应重启计时，更不应重发动作 */
        }
        /* 重新按下的第一拍就先跑一次 tick：处理 already-held 的调用方不丢长按 */
        k->down = true;
        k->hint_sent = false;
        k->long_fired = false;
        k->down_ms = now_ms;
        return;
    }

    if (!k->down) {
        return; /* 重复抬起：不再补发任何事件 */
    }

    /* 抬手前先把到期的长按补齐：用户按满 3s 但 tick 还没跑，不能因为松手而丢失意图 */
    if (!k->long_fired) {
        (void)app_key_tick(st, now_ms);
    }

    const bool was_long = k->long_fired;
    k->down = false;

    if (k->id == APP_KEY_SET && k->hint_sent) {
        /* 必须发的收尾事件：不收横条会一直挂在屏上，用户以为设备卡住 */
        post_empty(st, EV_UI_UNBIND_HOLD, 0U);
    }

    if (!was_long && (uint32_t)(now_ms - k->down_ms) < APP_KEY_SHORT_MAX_MS) {
        if (k->id == APP_KEY_SET) {
            /* SET 短按出码：载荷由 app_net 预置在 app_state.qr_payload，
             * 这里不传任何字节 —— SN 取不到时 ui_model 自然不进二维码页。 */
            post_empty(st, EV_UI_SHOW_QR, 0U);
        } else {
            post_action(st, k->id, APP_KEY_GESTURE_SHORT);
        }
    }

    k->hint_sent = false;
    k->long_fired = false;
}

bool app_key_unbind_pending(const app_key_states_t *st)
{
    if (st == NULL) {
        return false;
    }
    const app_key_one_t *k = &st->key[(uint8_t)APP_KEY_SET];
    return k->down && k->hint_sent;
}
