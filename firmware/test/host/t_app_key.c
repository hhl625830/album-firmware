/**
 * t_app_key.c — 4 个 ADC 物理键的手势映射 host 断言
 *
 * 最重要的一条：SET 长按取消（未到 3s 松手）时**一条数据都不清**——
 * 宿主侧只发 HOLD(0) 收横条，绝不发 EV_UI_UNBIND_CHOICE(1)。
 * 真机上误触导致清凭据会让用户以为相框丢了整个家庭。
 */
#include "t.h"

#include <string.h>

#include "app_key.h"

typedef struct {
    app_event_t ev[32];
    uint8_t     n;
} sink_t;

static app_err_t capture(const app_event_t *ev, void *ctx)
{
    sink_t *s = (sink_t *)ctx;
    if (s != NULL && s->n < 32U && ev != NULL) {
        s->ev[s->n++] = *ev;
    }
    return APP_OK;
}

static bool has(const sink_t *s, app_event_id_t id)
{
    for (uint8_t i = 0; i < s->n; i++) {
        if (s->ev[i].id == id) {
            return true;
        }
    }
    return false;
}

static const app_event_t *find(const sink_t *s, app_event_id_t id)
{
    for (uint8_t i = 0; i < s->n; i++) {
        if (s->ev[i].id == id) {
            return &s->ev[i];
        }
    }
    return NULL;
}

int main(void)
{
    app_key_states_t st;
    sink_t sink;

    t_begin("app_key 4 键语义");

    /* --- BSP 标签 → 键 ID：标签名是板级契约，拼错就等于按键失灵 --- */
    t_eq_int(app_key_from_label("VOLUME_UP"), APP_KEY_VOL_UP, "VOLUME_UP 映射");
    t_eq_int(app_key_from_label("VOLUME_DOWN"), APP_KEY_VOL_DOWN, "VOLUME_DOWN 映射");
    t_eq_int(app_key_from_label("MODE"), APP_KEY_MODE, "MODE 映射");
    t_eq_int(app_key_from_label("SET"), APP_KEY_SET, "SET 映射");
    t_eq_int(app_key_from_label("set"), APP_KEY_ID_MAX, "大小写错误不猜");
    t_eq_int(app_key_from_label(NULL), APP_KEY_ID_MAX, "NULL 标签忽略");

    /* --- SET 短按出码 --- */
    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_SET, true, 1000U);
    app_key_feed(&st, APP_KEY_SET, false, 1200U);
    t_eq_int(sink.n, 1, "SET 短按只发一条");
    t_true(has(&sink, EV_UI_SHOW_QR), "SET 短按 → EV_UI_SHOW_QR");
    t_true(!has(&sink, EV_KEY_ACTION), "SET 短按不混入通用按键事件");
    t_true(!has(&sink, EV_UI_UNBIND_ASK), "短按不请求解绑");

    /* 真机自然按键常见 0.9s：仍应算短按，不能要求用户练“点一下”的手速 */
    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_SET, true, 1000U);
    app_key_feed(&st, APP_KEY_SET, false, 1940U);
    t_true(has(&sink, EV_UI_SHOW_QR), "按住 940ms 仍算短按并出码");

    /* --- SET 长按 3s：进度 + 确认请求 --- */
    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_SET, true, 2000U);
    (void)app_key_tick(&st, 3200U); /* 1.2s：出横条 */
    t_true(has(&sink, EV_UI_UNBIND_HOLD), "按住 1.2s → HOLD 提示");
    t_true(!has(&sink, EV_UI_UNBIND_ASK), "1.2s 还不请求解绑");
    (void)app_key_tick(&st, 5000U); /* 3s：请求确认弹窗 */
    t_true(has(&sink, EV_UI_UNBIND_ASK), "按住 3s → ASK 确认");
    t_eq_int(sink.n, 2, "长按阶段只发两条（HOLD + ASK）");
    (void)app_key_tick(&st, 8000U);
    t_eq_int(sink.n, 2, "继续按住不重复触发");
    app_key_feed(&st, APP_KEY_SET, false, 9000U);
    t_true(!has(&sink, EV_UI_UNBIND_CHOICE), "长按松手也不直接确认（必须弹窗二次确认）");
    t_true(find(&sink, EV_UI_UNBIND_HOLD) != NULL, "松手前有 HOLD");
    t_true(find(&sink, EV_UI_UNBIND_ASK) != NULL, "ASK 已发出");

    /* --- 长按取消：只收横条，绝不发 CHOICE(1) --- */
    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_SET, true, 10000U);
    (void)app_key_tick(&st, 11200U);
    app_key_feed(&st, APP_KEY_SET, false, 12000U);
    t_eq_int(sink.n, 2, "取消路径：HOLD(1) + HOLD(0) 两条");
    {
        const app_event_t *hold = find(&sink, EV_UI_UNBIND_HOLD);
        t_true(hold != NULL && hold->len == 1U && hold->p.raw[0] == 1U,
               "第一条 HOLD(1) 出提示");
        uint8_t cleared = 0;
        for (uint8_t i = 0; i < sink.n; i++) {
            if (sink.ev[i].id == EV_UI_UNBIND_HOLD && sink.ev[i].p.raw[0] == 0U) {
                cleared++;
            }
        }
        t_eq_int(cleared, 1, "松手补一条 HOLD(0) 收起横条");
    }
    t_true(!has(&sink, EV_UI_UNBIND_ASK), "取消不发 ASK");
    t_true(!has(&sink, EV_UI_UNBIND_CHOICE), "取消不发 CHOICE → 一条数据都不清");

    /* --- MODE 长按 3s：重配网（EV_KEY_ACTION） --- */
    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_MODE, true, 20000U);
    (void)app_key_tick(&st, 23000U);
    t_true(has(&sink, EV_KEY_ACTION), "MODE 长按 → EV_KEY_ACTION");
    t_eq_int(find(&sink, EV_KEY_ACTION)->p.raw[0], APP_KEY_MODE, "键位 = MODE");
    t_eq_int(find(&sink, EV_KEY_ACTION)->p.raw[1], APP_KEY_GESTURE_LONG, "手势 = LONG");
    t_true(!has(&sink, EV_UI_UNBIND_ASK), "MODE 长按不触发解绑");

    /* --- VOL± 短按：音量键位区分 --- */
    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_VOL_UP, true, 30000U);
    app_key_feed(&st, APP_KEY_VOL_UP, false, 30100U);
    t_eq_int(sink.n, 1, "VOL+ 短按一条");
    t_eq_int(find(&sink, EV_KEY_ACTION)->p.raw[0], APP_KEY_VOL_UP, "VOL+ 键位正确");
    t_eq_int(find(&sink, EV_KEY_ACTION)->p.raw[1], APP_KEY_GESTURE_SHORT, "VOL+ 短按手势");

    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_VOL_DOWN, true, 31000U);
    app_key_feed(&st, APP_KEY_VOL_DOWN, false, 31100U);
    t_eq_int(find(&sink, EV_KEY_ACTION)->p.raw[0], APP_KEY_VOL_DOWN, "VOL- 键位正确");

    /* --- 抖动与边界 --- */
    memset(&sink, 0, sizeof(sink));
    app_key_init(&st, capture, &sink);
    app_key_feed(&st, APP_KEY_SET, true, 40000U);
    app_key_feed(&st, APP_KEY_SET, true, 40100U); /* 重复按下 */
    app_key_feed(&st, APP_KEY_SET, false, 41100U); /* 1100ms 边界：超过短按窗口 */
    t_eq_int(sink.n, 0, "抖动去重 + 超过 1s 边界不发短按");
    app_key_feed(&st, APP_KEY_SET, false, 41200U); /* 重复抬起 */
    t_eq_int(sink.n, 0, "重复抬起不补发");

    app_key_feed(&st, (app_key_id_t)APP_KEY_ID_MAX, true, 50000U);
    t_eq_int(sink.n, 0, "越界键 ID 被忽略");
    t_true(!app_key_unbind_pending(&st), "无按键时不处于解绑流程");

    return t_summary();
}
