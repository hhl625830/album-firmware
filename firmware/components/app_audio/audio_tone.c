/**
 * audio_tone.c — 播放侧正弦提示音生成（纯逻辑：只依赖 libc + app_audio.h）
 *
 * 为什么用 64 点表 + 32 位相位累加器而不是 sinf()：
 *   - 播放任务在实时域（核 1 prio 21），每 20ms 要出一帧 320 点。libm 的 sinf 在 RV32 上
 *     要做参数归约，单点几十个周期，320 点就把一帧预算吃掉一截，而且结果还随 libm 版本漂；
 *   - 表查 + 一次 64 位加法（编译期常量除法）是确定的几条指令，相位跨帧连续，拆成 20ms
 *     帧生成与一次生成逐样本一致 —— host 可以用整数精确断言这一点。
 *
 * 为什么表长 64：一个周期 64 点、每点步进 32 位相位的最高 6 位。16kHz 下 1kHz 正好每样本
 * 进 4 格（每周期 16 点），440Hz 也能到 ±0.02% 以内的频率精度，音色干净度足够做自检音与
 * 唤醒提示音（earcon）。
 */
#include "app_audio.h"

/** sin(2πi/64) × 8000 四舍五入（幅度 ≈ -12dBFS：既不削顶，也不至于被 PA/音量曲线压没） */
static const int16_t s_sine64[APP_AUDIO_TONE_TABLE_LEN] = {
        0,   784,  1561,  2322,  3061,  3771,  4445,  5075,
     5657,  6184,  6652,  7055,  7391,  7656,  7846,  7961,
     8000,  7961,  7846,  7656,  7391,  7055,  6652,  6184,
     5657,  5075,  4445,  3771,  3061,  2322,  1561,   784,
        0,  -784, -1561, -2322, -3061, -3771, -4445, -5075,
    -5657, -6184, -6652, -7055, -7391, -7656, -7846, -7961,
    -8000, -7961, -7846, -7656, -7391, -7055, -6652, -6184,
    -5657, -5075, -4445, -3771, -3061, -2322, -1561,  -784,
};

/** 频率钳位：0 = 静音；上限 rate/3（64 点表每周期最少 3 点，再高就会出现混叠） */
static uint32_t tone_clamp_freq(uint32_t freq_hz, uint32_t rate_hz)
{
    const uint32_t max_f = rate_hz / 3U;
    return (freq_hz > max_f) ? max_f : freq_hz;
}

/** 每个样本的相位增量（Q32：一整圈 = 2^32） */
static uint32_t tone_phase_step(uint32_t freq_hz, uint32_t rate_hz)
{
    return (uint32_t)(((uint64_t)freq_hz << 32) / (uint64_t)rate_hz);
}

static int16_t tone_sample_at(uint32_t phase_q32)
{
    return s_sine64[(phase_q32 >> 26) & (APP_AUDIO_TONE_TABLE_LEN - 1U)];
}

size_t audio_tone_samples_for_ms(uint32_t ms, uint32_t rate_hz)
{
    if (ms == 0U || rate_hz == 0U) {
        return 0U;
    }
    return (size_t)(((uint64_t)ms * (uint64_t)rate_hz) / 1000ULL);
}

void audio_tone_sine_mono(int16_t *out, size_t frames, uint32_t *phase_q32, uint32_t freq_hz,
                          uint32_t rate_hz)
{
    if (out == NULL || phase_q32 == NULL || frames == 0U || rate_hz == 0U) {
        return;
    }
    const uint32_t f = tone_clamp_freq(freq_hz, rate_hz);
    if (f == 0U) {
        /* 静音不推进相位：调用方事后改频不会因为「静了多久」而跳相 */
        for (size_t i = 0; i < frames; i++) {
            out[i] = 0;
        }
        return;
    }
    const uint32_t step = tone_phase_step(f, rate_hz);
    uint32_t       ph   = *phase_q32;
    for (size_t i = 0; i < frames; i++) {
        out[i] = tone_sample_at(ph);
        ph += step;
    }
    *phase_q32 = ph;
}

void audio_tone_sine_stereo(int16_t *out_interleaved2ch, size_t frames, uint32_t *phase_q32,
                            uint32_t freq_hz, uint32_t rate_hz)
{
    if (out_interleaved2ch == NULL || phase_q32 == NULL || frames == 0U || rate_hz == 0U) {
        return;
    }
    const uint32_t f = tone_clamp_freq(freq_hz, rate_hz);
    if (f == 0U) {
        for (size_t i = 0; i < 2U * frames; i++) {
            out_interleaved2ch[i] = 0;
        }
        return;
    }
    const uint32_t step = tone_phase_step(f, rate_hz);
    uint32_t       ph   = *phase_q32;
    for (size_t i = 0; i < frames; i++) {
        const int16_t s = tone_sample_at(ph);
        out_interleaved2ch[2U * i]      = s;
        out_interleaved2ch[2U * i + 1U] = s;
        ph += step;
    }
    *phase_q32 = ph;
}
