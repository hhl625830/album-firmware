/**
 * voice_pcm.c — carry 累加器与单声道电平（见 voice_pcm.h）
 *
 * 本文件不 include 任何 FreeRTOS / esp 头，也不调用 sqrtf：host 单测用系统 cc 直接编译，
 * 不额外链接 libm。整数开方在这里够用（判据只有「这一路有多响」，不是测量仪表）。
 *
 * 降混不在这里：它属于采集格式的用法，见 app_audio/audio_pcm.c。
 */
#include "voice_pcm.h"

#include <string.h>

/** 整数平方根（向下取整）。只用于电平判据，精度无关 */
static uint32_t isqrt_u64(uint64_t v)
{
    uint64_t rem  = v;
    uint64_t root = 0;
    uint64_t bit  = (uint64_t)1U << 62; /* 不大于 UINT64_MAX 的最大 2 的偶次幂 */

    while (bit > rem) {
        bit >>= 2;
    }
    while (bit != 0U) {
        if (rem >= root + bit) {
            rem -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)root;
}

uint32_t voice_rms(const int16_t *pcm, size_t samples)
{
    if (pcm == NULL || samples == 0U) {
        return 0U;
    }

    /* 320 样本 × 32767² ≈ 3.4e11，超出 uint32，必须用 uint64 累加 */
    uint64_t sumsq = 0U;
    for (size_t i = 0; i < samples; i++) {
        const int32_t v = pcm[i];
        sumsq += (uint64_t)((int64_t)v * v);
    }
    return isqrt_u64(sumsq / (uint64_t)samples);
}

void voice_aec_interleave(const int16_t *mic, const int16_t *ref, size_t samples, int16_t *out)
{
    if (mic == NULL || ref == NULL || out == NULL) {
        return;
    }
    /* 从后往前写，天然支持 out 与 mic/ref 部分重叠（AFE 喂帧热路径不额外搬一次） */
    for (size_t i = samples; i > 0U; i--) {
        const size_t k = i - 1U;
        out[2U * k]     = mic[k];
        out[2U * k + 1U] = ref[k];
    }
}

void voice_carry_reset(voice_carry_t *c)
{
    if (c == NULL) {
        return;
    }
    /* 不清数组内容：carry.n 才是真相，下一帧一定会覆盖。4096 样本 memset
     * 在 prio19 上要几十微秒，而它唯一的好处是让「少喂一帧」的 bug 看起来不像 bug。 */
    c->n = 0U;
}

size_t voice_carry_push(voice_carry_t *c, const int16_t *interleaved2ch, size_t frames, size_t chunk)
{
    const size_t capacity = APP_VOICE_CARRY_SAMPLES * 2U;
    if (c == NULL || interleaved2ch == NULL || chunk == 0U || chunk > APP_VOICE_CARRY_SAMPLES ||
        frames > SIZE_MAX / 2U) {
        return 0U;
    }

    size_t n = frames * 2U; /* 每通道 frames → 交织样本 2×frames */
    if (n > capacity) {
        /* 单次输入就超过整个累加器：只留最新的尾部（正常路径不可能发生，
         * 采集帧是 2×320，容量是 2×2048。触发即说明帧长被改而没改容量） */
        interleaved2ch += (n - capacity);
        n = capacity;
        c->n = 0U;
    }

    if (c->n + n > capacity) {
        /* 丢最老的交织样本腾地方（M/R 成对丢，绝不能只丢一路造成相位错位）。
         * 丢老不丢新：用户刚说的两个字比 200ms 前的重要 */
        const size_t overflow = c->n + n - capacity;
        if (overflow >= c->n) {
            c->n = 0U;
        } else {
            memmove(c->carry, c->carry + overflow, (c->n - overflow) * sizeof(int16_t));
            c->n -= overflow;
        }
    }

    memcpy(c->carry + c->n, interleaved2ch, n * sizeof(int16_t));
    c->n += n;

    return c->n / (chunk * 2U);
}

const int16_t *voice_carry_head(const voice_carry_t *c)
{
    if (c == NULL) {
        return NULL;
    }
    return c->carry;
}

void voice_carry_consume(voice_carry_t *c, size_t chunk)
{
    if (c == NULL || chunk == 0U || chunk > APP_VOICE_CARRY_SAMPLES) {
        return;
    }
    const size_t samples = chunk * 2U;
    if (samples >= c->n) {
        c->n = 0U;
        return;
    }
    memmove(c->carry, c->carry + samples, (c->n - samples) * sizeof(int16_t));
    c->n -= samples;
}
