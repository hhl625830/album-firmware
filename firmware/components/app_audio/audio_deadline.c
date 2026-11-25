/**
 * audio_deadline.c — 帧节拍期限判定（纯逻辑，见 audio_deadline.h 头注释）
 *
 * 只依赖 libc，不碰任何 esp 头，host 单测可直接编译（t_audio_deadline.c）。
 */
#include <stddef.h>

#include "audio_deadline.h"

void audio_deadline_init(audio_deadline_t *d, const audio_deadline_cfg_t *cfg)
{
    if (d == NULL) {
        return;
    }

    if (cfg != NULL) {
        d->cfg = *cfg;
    } else {
        /* 全零配置：expect/tol/degrade/recover 都为 0，observe 只记基准不判定 */
        const audio_deadline_cfg_t zero = { 0U, 0U, 0U, 0U, 0U };
        d->cfg = zero;
    }

    d->has_prev = false;
    d->prev_us = 0U;
    d->warmup_left = d->cfg.warmup_frames;
    d->violations = 0U;
    d->late_count = 0U;
    d->early_count = 0U;
    d->consecutive_violations = 0U;
    d->consecutive_ok = 0U;
    d->degraded = false;
}

bool audio_deadline_observe(audio_deadline_t *d, uint64_t now_us)
{
    if (d == NULL) {
        return false;
    }

    /* 首帧：只建立基准，不判定（没有上一帧就无从算间隔） */
    if (!d->has_prev) {
        d->has_prev = true;
        d->prev_us = now_us;
        return d->degraded;
    }

    /* warmup：起振期 I2S 节拍未稳，跳过判定但推进基准 */
    if (d->warmup_left > 0U) {
        d->warmup_left--;
        d->prev_us = now_us;
        return d->degraded;
    }

    /* expect_us == 0 = 未启用判定（cfg 传 NULL 的哨兵值）：只推进基准，不判违规。
     * 期望帧间隔为 0 没有任何物理意义，所以拿它当「未配置」的信号是安全的 */
    if (d->cfg.expect_us == 0U) {
        d->prev_us = now_us;
        return d->degraded;
    }

    /* 时间戳回绕防御：64 位微秒回绕要几十万年，实际不可能，但防御性按下溢处理，
     * 避免 now < prev 时减出天文数字把「回绕」误判成一次超大迟到 */
    const uint64_t delta = (now_us >= d->prev_us) ? (now_us - d->prev_us) : 0ULL;
    d->prev_us = now_us;

    const uint32_t expect = d->cfg.expect_us;
    const uint32_t tol = d->cfg.tol_us;
    const bool late = delta > (uint64_t)expect + (uint64_t)tol;
    /* 早到判定只在 tol < expect 时成立：tol >= expect 是异常配置（容差比帧长还大），
     * 此时 expect-tol 会下溢，直接禁用早到判定而不是算出错误结论 */
    const bool early = (tol < expect) && (delta < (uint64_t)expect - (uint64_t)tol);

    if (late || early) {
        if (late) {
            d->late_count++;
        }
        if (early) {
            d->early_count++;
        }
        d->violations++;
        d->consecutive_violations++;
        d->consecutive_ok = 0U;
        if (!d->degraded && d->consecutive_violations >= d->cfg.degrade_after) {
            d->degraded = true;
        }
    } else {
        d->consecutive_violations = 0U;
        d->consecutive_ok++;
        if (d->degraded && d->consecutive_ok >= d->cfg.recover_after) {
            d->degraded = false;
        }
    }

    return d->degraded;
}

void audio_deadline_resync(audio_deadline_t *d)
{
    if (d == NULL) {
        return;
    }
    d->has_prev = false;
    d->prev_us = 0U;
    d->warmup_left = d->cfg.warmup_frames;
    d->consecutive_violations = 0U;
    d->consecutive_ok = 0U;
    d->degraded = false;
    /* violations / late_count / early_count 保留：那是开机以来的累计遥测 */
}
