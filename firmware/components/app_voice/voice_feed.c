/**
 * voice_feed.c — AFE feed 失败决策器（纯逻辑实现，见 voice_feed.h 的 bug 说明）
 */
#include <stddef.h> /* NULL */

#include "voice_feed.h"

app_err_t afe_feed_ret_to_err(int raw, size_t chunk)
{
    /* chunk 暂不参与判定（单位 samples/bytes 未定）；保留在签名里供日志对照与
     * 将来加合法性校验。判定唯一依据是 raw>0，见 voice_feed.h 的根因说明。 */
    (void)chunk;
    return (raw > 0) ? APP_OK : APP_ERR_AFE;
}

void voice_feed_gate_init(voice_feed_gate_t *gate)
{
    if (gate == NULL) {
        return;
    }
    gate->fail_streak = 0U;
    gate->feed_total  = 0U;
    gate->feed_fail   = 0U;
    gate->reset_count = 0U;
}

voice_feed_decision_t voice_feed_on_attempt(voice_feed_gate_t *gate, app_err_t feed_ret)
{
    if (gate == NULL) {
        /* 防御：无状态可用时只能要求调用方 reset 并止步，不能假装成功而 consume
         * （那样会把没喂进 AFE 的音频从 carry 里删掉，等于静默丢音频）。 */
        return VFD_RESET_ABORT;
    }

    gate->feed_total++;

    if (feed_ret == APP_OK) {
        gate->fail_streak = 0U; /* 一次成功即认为 AFE 恢复，清零连续失败 */
        return VFD_CONSUME;
    }

    gate->feed_fail++;
    gate->fail_streak++;
    if (gate->fail_streak >= VOICE_FEED_RESET_THRESHOLD) {
        gate->fail_streak = 0U; /* 计数归零，避免 reset 后立刻又触发第二次 */
        gate->reset_count++;
        return VFD_RESET_ABORT;
    }
    return VFD_HOLD;
}
