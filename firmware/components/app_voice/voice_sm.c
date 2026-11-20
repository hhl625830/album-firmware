/**
 * voice_sm.c — 语音状态机实现（纯逻辑，见 voice_sm.h 的迁移图与约定）
 *
 * 所有阈值来自 app_voice.h（设计 §8.2：常量唯一真相），本文件不出现字面数字。
 */
#include "voice_sm.h"

/**
 * 单帧时间增量的上限。取值与理由写在 voice_sm.h（VSM_FRAME_DT_CLAMP_MS）——
 * 之所以不写在本文件里，是因为 host 用例要断言这条截断确实生效：
 * 一个只在 .c 里的魔数，改了不会有任何测试变红。
 */
#define VSM_FRAME_DT_MAX_MS VSM_FRAME_DT_CLAMP_MS

/** 帧间隔（ms），并把 t_last 推到 now。时间回退（理论上不会发生）按 0 处理 */
static uint32_t take_dt(vsm_t *s, uint32_t now_ms)
{
    uint32_t dt = (now_ms >= s->t_last) ? (now_ms - s->t_last) : 0U;
    s->t_last = now_ms;
    if (dt > VSM_FRAME_DT_MAX_MS) {
        dt = VSM_FRAME_DT_MAX_MS;
    }
    return dt;
}

/** 录音收尾：有效语音够就送出去，不够就丢弃 */
static vsm_out_t finish_recording(vsm_t *s, uint32_t now_ms)
{
    const bool enough = (s->speech_ms >= APP_VOICE_MIN_SPEECH_MS);
    s->st      = VSM_IDLE;
    s->t_state = now_ms;
    s->hold_ms = 0U;
    return enough ? VSM_OUT_REC_END : VSM_OUT_REC_ABORT;
}

void vsm_init(vsm_t *s, uint32_t now_ms)
{
    if (s == NULL) {
        return;
    }
    s->st         = VSM_IDLE;
    s->t_state    = now_ms;
    s->t_onset    = 0U;
    s->t_last     = now_ms;
    s->speech_ms  = 0U;
    s->silence_ms = 0U;
    s->hold_ms    = 0U;
}

vsm_out_t vsm_on_wake(vsm_t *s, uint32_t now_ms, bool *ignored)
{
    if (ignored != NULL) {
        *ignored = false;
    }
    if (s == NULL) {
        return VSM_OUT_NONE;
    }
    if (s->st != VSM_IDLE) {
        /* 录音中 / 上行中 / 驻留中再喊一声：忽略，但要让调用方记一次账。
         * 不打断当前轮是产品决定：打断会让「说了一半被自己喊停」变成常见故障 */
        if (ignored != NULL) {
            *ignored = true;
        }
        return VSM_OUT_NONE;
    }

    s->st         = VSM_LISTENING;
    s->t_state    = now_ms;
    s->t_last     = now_ms;
    s->t_onset    = 0U;
    s->speech_ms  = 0U;
    s->silence_ms = 0U;
    s->hold_ms    = 0U;
    return VSM_OUT_WAKE;
}

vsm_out_t vsm_on_frame(vsm_t *s, uint32_t now_ms, bool vad_speech)
{
    if (s == NULL) {
        return VSM_OUT_NONE;
    }

    switch (s->st) {
        case VSM_LISTENING: {
            (void)take_dt(s, now_ms);
            if (vad_speech) {
                s->st         = VSM_RECORDING;
                s->t_state    = now_ms; /* 录音时长的起点 = 起音，不是唤醒 */
                s->t_onset    = now_ms;
                s->speech_ms  = 0U;
                s->silence_ms = 0U;
                return VSM_OUT_ONSET;
            }
            /* 5s 窗口从唤醒算起。到期静默回 IDLE：屏上「我在听」要撤掉，
             * 但**不给任何文案** —— 误唤醒的用户不该被告知「刚才没人说话」 */
            if ((uint32_t)(now_ms - s->t_state) >= APP_VOICE_ONSET_WINDOW_MS) {
                s->st      = VSM_IDLE;
                s->t_state = now_ms;
                return VSM_OUT_REC_ABORT;
            }
            return VSM_OUT_NONE;
        }

        case VSM_RECORDING: {
            const uint32_t dt = take_dt(s, now_ms);
            if (vad_speech) {
                s->speech_ms += dt;
                s->silence_ms = 0U;
            } else {
                s->silence_ms += dt;
            }

            /* 上限优先于判停：正好卡在 10s 又刚好静音时，走的也是「送出去」这条路 */
            if ((uint32_t)(now_ms - s->t_state) >= APP_VOICE_REC_MAX_MS) {
                return finish_recording(s, now_ms);
            }
            if (s->silence_ms >= APP_VOICE_SILENCE_END_MS) {
                return finish_recording(s, now_ms);
            }
            return VSM_OUT_NONE;
        }

        case VSM_IDLE:
        case VSM_BUSY:
        case VSM_HOLD:
        default:
            /* 这些状态没有「该处理的音频」：IDLE 只喂 wakenet（唤醒走 on_wake），
             * BUSY/HOLD 麦克风是关的，根本不该有帧进到这里 */
            return VSM_OUT_NONE;
    }
}

vsm_out_t vsm_on_tick(vsm_t *s, uint32_t now_ms)
{
    if (s == NULL || s->st != VSM_HOLD) {
        return VSM_OUT_NONE;
    }
    if (s->hold_ms == 0U) {
        return VSM_OUT_NONE;
    }
    if ((uint32_t)(now_ms - s->t_state) >= s->hold_ms) {
        s->st      = VSM_IDLE;
        s->t_state = now_ms;
        s->hold_ms = 0U;
        return VSM_OUT_HOLD_END;
    }
    return VSM_OUT_NONE;
}

vsm_out_t vsm_on_cancel(vsm_t *s, uint32_t now_ms)
{
    if (s == NULL) {
        return VSM_OUT_NONE;
    }
    if (s->st != VSM_LISTENING && s->st != VSM_RECORDING) {
        /* IDLE 没有可取消的；BUSY 取消不了（请求已经发出去了，结果必须收完
         * 才对齐一次往返的幂等键）；HOLD 让它自然到期 —— 驻留本身就是「别理我」 */
        return VSM_OUT_NONE;
    }
    s->st      = VSM_IDLE;
    s->t_state = now_ms;
    s->hold_ms = 0U;
    return VSM_OUT_REC_ABORT;
}

bool vsm_should_feed_wakenet(const vsm_t *s)
{
    return (s != NULL) && (s->st == VSM_IDLE);
}

bool vsm_mic_wanted(const vsm_t *s)
{
    if (s == NULL) {
        return false;
    }
    return (s->st == VSM_IDLE) || (s->st == VSM_LISTENING) || (s->st == VSM_RECORDING);
}

void vsm_enter_busy(vsm_t *s, uint32_t now_ms)
{
    if (s == NULL) {
        return;
    }
    s->st      = VSM_BUSY;
    s->t_state = now_ms;
    s->t_last  = now_ms;
    s->hold_ms = 0U;
}

void vsm_enter_hold(vsm_t *s, uint32_t now_ms, uint32_t hold_ms)
{
    if (s == NULL) {
        return;
    }
    s->st      = VSM_HOLD;
    s->t_state = now_ms;
    s->t_last  = now_ms;
    s->hold_ms = hold_ms;
}

vsm_state_t vsm_state(const vsm_t *s)
{
    return (s != NULL) ? s->st : VSM_IDLE;
}
