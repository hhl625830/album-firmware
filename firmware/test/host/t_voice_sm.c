/**
 * t_voice_sm.c — 语音状态机的 host 单测（PRD 每一条时间边界一条用例）
 *
 * 时间用「喂帧推进」模拟：真实帧长 32ms（AFE 512 样本 @16k），一次调用推进 32ms。
 * 所有断言的帧数都是从这里算出来的，注释里写了算式 —— 改阈值时必须同步改算式，
 * 这是刻意的：改了产品参数而测试还绿，那测试就没有意义了。
 */
#include "t.h"

#include "voice_sm.h"

static uint32_t g_now;

/** 重新起一个干净的场景：t0 = 1000（不从 0 开始，专门抓「把 0 当未初始化」的 bug） */
static void scene(vsm_t *s)
{
    g_now = 1000U;
    vsm_init(s, g_now);
}

/**
 * 连续喂帧直到出现非 NONE 的输出。
 * 返回出现输出的帧序号（第几次喂帧，从 1 开始），0 表示 frames 帧内没出现。
 * `*out` 记录那次输出。
 */
static int feed_until(vsm_t *s, int frames, bool speech, vsm_out_t *out)
{
    for (int i = 0; i < frames; i++) {
        g_now += 32U;
        const vsm_out_t o = vsm_on_frame(s, g_now, speech);
        if (o != VSM_OUT_NONE) {
            if (out != NULL) {
                *out = o;
            }
            return i + 1;
        }
    }
    return 0;
}

static void test_idle_and_wake(void)
{
    t_begin("voice_sm / IDLE 与唤醒");

    vsm_t s;
    scene(&s);

    t_eq_int((long)vsm_state(&s), VSM_IDLE, "init 落在 IDLE");
    t_true(vsm_should_feed_wakenet(&s), "IDLE 才喂 wakenet");
    t_true(vsm_mic_wanted(&s), "IDLE 需要麦克风（常驻监听）");

    bool ignored = true;
    t_eq_int((long)vsm_on_wake(&s, g_now + 10U, &ignored), VSM_OUT_WAKE, "IDLE 收到唤醒 → WAKE");
    t_true(!ignored, "首次唤醒不算被忽略");
    t_eq_int((long)vsm_state(&s), VSM_LISTENING, "唤醒后进 LISTENING");
    t_true(!vsm_should_feed_wakenet(&s), "等待起音期间关掉 wakenet");
    t_true(vsm_mic_wanted(&s), "等待起音期间麦必须开着");

    /* 第二轮：录音中再喊一声必须被忽略（不打断当前轮） */
    vsm_t r;
    scene(&r);
    (void)vsm_on_wake(&r, g_now, NULL);
    (void)feed_until(&r, 1, true, NULL); /* 起音 → RECORDING */
    t_eq_int((long)vsm_state(&r), VSM_RECORDING, "已在录音");

    bool ign2 = false;
    t_eq_int((long)vsm_on_wake(&r, g_now + 5U, &ign2), VSM_OUT_NONE, "录音中唤醒被忽略");
    t_true(ign2, "并置 ignored（调用方据此记 WAKE_IGNORED_BUSY）");
    t_eq_int((long)vsm_state(&r), VSM_RECORDING, "状态不变");

    /* HOLD 期间同样忽略 */
    vsm_enter_hold(&r, g_now, APP_VOICE_ERR_HOLD_MS);
    bool ign3 = false;
    t_eq_int((long)vsm_on_wake(&r, g_now + 5U, &ign3), VSM_OUT_NONE, "驻留期唤醒被忽略");
    t_true(ign3, "驻留期同样置 ignored");
}

static void test_onset(void)
{
    t_begin("voice_sm / 起音");

    vsm_t s;
    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);

    /* 第 1 帧就是人声 → 立刻 ONSET */
    g_now += 32U;
    t_eq_int((long)vsm_on_frame(&s, g_now, true), VSM_OUT_ONSET, "人声帧 → ONSET");
    t_eq_int((long)vsm_state(&s), VSM_RECORDING, "起音后进 RECORDING");
    t_eq_int((long)s.t_onset, (long)g_now, "t_onset 记的是起音时刻（不是唤醒时刻）");
    t_eq_int((long)s.t_state, (long)g_now, "录音计时从起音起算");
}

static void test_onset_window(void)
{
    t_begin("voice_sm / 起音窗口 5000ms");

    vsm_t s;
    scene(&s);
    const uint32_t t_wake = g_now;
    (void)vsm_on_wake(&s, t_wake, NULL);

    /* 静音帧 32ms，需要 (now - t_wake) >= 5000 → 5000/32 = 156.25 → 第 157 帧 */
    vsm_out_t out = VSM_OUT_NONE;
    const int at = feed_until(&s, 200, false, &out);

    t_eq_int(at, 157, "第 157 帧（5024ms）触发窗口到期");
    t_eq_int((long)out, VSM_OUT_REC_ABORT, "到期输出 REC_ABORT（调用方按 IDLE 处理，无文案）");
    t_eq_int((long)vsm_state(&s), VSM_IDLE, "回 IDLE");
    t_eq_int((long)s.t_onset, 0, "本轮从未起音");

    /* 156 帧（4992ms）时还必须在等：差一帧就提前放弃是所有「喊了没反应」的来源 */
    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);
    (void)feed_until(&s, 156, false, NULL);
    t_eq_int((long)vsm_state(&s), VSM_LISTENING, "4992ms 仍在等起音");
}

static void test_silence_end(void)
{
    t_begin("voice_sm / 静音判停 1200ms");

    vsm_t s;
    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);

    g_now += 32U;
    (void)vsm_on_frame(&s, g_now, true); /* 起音帧 */

    /* 有效语音 400ms → 400/32 = 12.5 → 13 帧（416ms） */
    const int speech_frames = feed_until(&s, 13, true, NULL);
    t_eq_int(speech_frames, 0, "连续人声不产生输出");
    t_eq_int((long)s.speech_ms, 13L * 32, "累计人声 416ms");

    /* 静音 1200ms → 1200/32 = 37.5 → 第 38 帧（1216ms）判停 */
    vsm_out_t out = VSM_OUT_NONE;
    const int at = feed_until(&s, 60, false, &out);
    t_eq_int(at, 38, "第 38 帧（1216ms 静音）判停");
    t_eq_int((long)out, VSM_OUT_REC_END, "有效语音足够 → REC_END（送出去）");
    t_eq_int((long)vsm_state(&s), VSM_IDLE, "判停后回 IDLE（调用方随后进 BUSY）");
}

static void test_min_speech(void)
{
    t_begin("voice_sm / 有效语音 400ms 下限");

    vsm_t s;
    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);
    g_now += 32U;
    (void)vsm_on_frame(&s, g_now, true); /* 起音 */

    /* 只说了 10 帧（320ms）就安静 → 不足 400ms，必须丢弃而不是上传 */
    (void)feed_until(&s, 10, true, NULL);
    t_eq_int((long)s.speech_ms, 320, "累计人声 320ms");

    vsm_out_t out = VSM_OUT_NONE;
    (void)feed_until(&s, 60, false, &out);
    t_eq_int((long)out, VSM_OUT_REC_ABORT, "不足 400ms → REC_ABORT（不上行）");

    /* 12 帧 = 384ms 仍然不够 */
    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);
    g_now += 32U;
    (void)vsm_on_frame(&s, g_now, true);
    (void)feed_until(&s, 12, true, NULL);
    vsm_out_t out2 = VSM_OUT_NONE;
    (void)feed_until(&s, 60, false, &out2);
    t_eq_int((long)out2, VSM_OUT_REC_ABORT, "384ms 仍判不足（边界取 >= 400）");
}

static void test_rec_max(void)
{
    t_begin("voice_sm / 录音上限 10000ms");

    vsm_t s;
    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);
    g_now += 32U;
    (void)vsm_on_frame(&s, g_now, true);

    /* 一直说不停：10s 上限 → 10000/32 = 312.5 → 第 313 帧（10016ms） */
    vsm_out_t out = VSM_OUT_NONE;
    const int at = feed_until(&s, 400, true, &out);
    t_eq_int(at, 313, "第 313 帧（10016ms）触到上限");
    t_eq_int((long)out, VSM_OUT_REC_END, "上限按「送出去」处理，不丢弃");
}

static void test_cancel(void)
{
    t_begin("voice_sm / 取消");

    vsm_t s;
    scene(&s);
    t_eq_int((long)vsm_on_cancel(&s, g_now), VSM_OUT_NONE, "IDLE 取消无效果");

    (void)vsm_on_wake(&s, g_now, NULL);
    t_eq_int((long)vsm_on_cancel(&s, g_now + 100U), VSM_OUT_REC_ABORT, "LISTENING 取消 → ABORT");
    t_eq_int((long)vsm_state(&s), VSM_IDLE, "取消后回 IDLE");

    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);
    g_now += 32U;
    (void)vsm_on_frame(&s, g_now, true);
    t_eq_int((long)vsm_on_cancel(&s, g_now + 200U), VSM_OUT_REC_ABORT, "RECORDING 取消 → ABORT");

    vsm_enter_busy(&s, g_now);
    t_eq_int((long)vsm_on_cancel(&s, g_now + 200U), VSM_OUT_NONE, "BUSY 不可取消（请求已发出）");

    vsm_enter_hold(&s, g_now, APP_VOICE_ERR_HOLD_MS);
    t_eq_int((long)vsm_on_cancel(&s, g_now + 200U), VSM_OUT_NONE, "HOLD 不响应取消（让它到期）");
}

static void test_hold(void)
{
    t_begin("voice_sm / 驻留");

    vsm_t s;
    scene(&s);
    vsm_enter_hold(&s, g_now, APP_VOICE_ERR_HOLD_MS);
    t_eq_int((long)vsm_state(&s), VSM_HOLD, "进 HOLD");
    t_true(!vsm_mic_wanted(&s), "HOLD 关麦");
    t_true(!vsm_should_feed_wakenet(&s), "HOLD 不喂 wakenet");

    t_eq_int((long)vsm_on_tick(&s, g_now + APP_VOICE_ERR_HOLD_MS - 1U), VSM_OUT_NONE,
             "2999ms 仍在驻留");
    t_eq_int((long)vsm_on_tick(&s, g_now + APP_VOICE_ERR_HOLD_MS), VSM_OUT_HOLD_END,
             "3000ms 驻留结束");
    t_eq_int((long)vsm_state(&s), VSM_IDLE, "回 IDLE");

    /* hold_ms = 0 表示「不自动结束」（等外部信号，如 EV_PHOTO_READY） */
    scene(&s);
    vsm_enter_hold(&s, g_now, 0U);
    t_eq_int((long)vsm_on_tick(&s, g_now + 600000U), VSM_OUT_NONE, "hold_ms=0 永不自动到期");

    /* EMPTY 用 6000ms：同一套机制，只是参数不同 */
    scene(&s);
    vsm_enter_hold(&s, g_now, APP_VOICE_EMPTY_HOLD_MS);
    t_eq_int((long)vsm_on_tick(&s, g_now + APP_VOICE_EMPTY_HOLD_MS - 1U), VSM_OUT_NONE,
             "EMPTY 5999ms 未到期");
    t_eq_int((long)vsm_on_tick(&s, g_now + APP_VOICE_EMPTY_HOLD_MS), VSM_OUT_HOLD_END,
             "EMPTY 6000ms 到期");
}

static void test_busy(void)
{
    t_begin("voice_sm / BUSY");

    vsm_t s;
    scene(&s);
    vsm_enter_busy(&s, g_now);
    t_eq_int((long)vsm_state(&s), VSM_BUSY, "进 BUSY");
    t_true(!vsm_mic_wanted(&s), "BUSY 关麦");
    t_true(!vsm_should_feed_wakenet(&s), "BUSY 不喂 wakenet");
    g_now += 32U;
    t_eq_int((long)vsm_on_frame(&s, g_now, true), VSM_OUT_NONE, "BUSY 下帧被忽略");
    t_eq_int((long)vsm_on_tick(&s, g_now + 60000U), VSM_OUT_NONE, "BUSY 不会自己超时");
    t_eq_int((long)vsm_state(&s), VSM_BUSY, "仍 BUSY");
}

static void test_dt_clamp(void)
{
    t_begin("voice_sm / 帧间隔截断");

    vsm_t s;
    scene(&s);
    (void)vsm_on_wake(&s, g_now, NULL);
    g_now += 32U;
    (void)vsm_on_frame(&s, g_now, true);

    /* 卡顿 5s 后回来：dt 记 200ms，不是 5000ms —— 否则一次卡顿就会把
     * 「静音 1.2s」一次冲过线，把用户刚说的一半截断 */
    g_now += 5000U;
    t_eq_int((long)vsm_on_frame(&s, g_now, false), VSM_OUT_NONE, "卡顿帧不判停");
    t_eq_int((long)s.silence_ms, (long)VSM_FRAME_DT_CLAMP_MS, "dt 被截到 200ms");

    /* 时间回退（单调时钟不该发生，但要能安全度过） */
    t_eq_int((long)vsm_on_frame(&s, g_now - 1000U, false), VSM_OUT_NONE, "时间回退不崩");
}

int main(void)
{
    test_idle_and_wake();
    test_onset();
    test_onset_window();
    test_silence_end();
    test_min_speech();
    test_rec_max();
    test_cancel();
    test_hold();
    test_busy();
    test_dt_clamp();
    return t_summary();
}
