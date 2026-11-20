/**
 * voice_rec.c — 录音缓冲与 WAV 就地打包（见 voice_rec.h 的布局说明）
 *
 * 采样格式是冻结的：16000Hz / 16bit / 单声道（app_audio.h 的 APP_AUDIO_RATE_HZ）。
 * 这里把三个数写成编译期常量而不是运行时参数 —— 后端 voice-audio.ts 的 WAV 校验
 * 就硬性要求这三个值（VOICE_SAMPLE_RATE / VOICE_BITS_PER_SAMPLE / VOICE_CHANNELS），
 * 任何一侧改了都要两边同时改，参数化只会让「改了一边」变得更容易。
 */
#include "voice_rec.h"

#include <string.h>

#define REC_RATE_HZ        16000U
#define REC_BITS_PER_SAMPLE 16U
#define REC_CHANNELS       1U
/** 字节率 = 16000 × 1 × 2 = 32000 B/s；块对齐 = 1 × 2 = 2 */
#define REC_BYTE_RATE      (REC_RATE_HZ * REC_CHANNELS * (REC_BITS_PER_SAMPLE / 8U))
#define REC_BLOCK_ALIGN    (REC_CHANNELS * (REC_BITS_PER_SAMPLE / 8U))
/** 32 字节 / 毫秒（16kHz × 16bit × 1ch ⇒ 32000 B/s） */
#define REC_BYTES_PER_MS   (REC_BYTE_RATE / 1000U)

/** PCM 可用容量：总容量扣掉头部空间 */
static size_t pcm_capacity(const voice_rec_t *r)
{
    return (r->cap > VOICE_REC_WAV_HEADER_BYTES) ? (r->cap - VOICE_REC_WAV_HEADER_BYTES) : 0U;
}

/** 本轮 PCM 上限：容量与 10s 政策取小 */
static size_t pcm_limit(const voice_rec_t *r)
{
    const size_t cap = pcm_capacity(r);
    const size_t pol = (size_t)APP_VOICE_REC_PCM_MAX_BYTES;
    return (cap < pol) ? cap : pol;
}

static void put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

app_err_t voice_rec_begin(voice_rec_t *r, uint8_t *buf, size_t cap)
{
    if (r == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    r->buf       = NULL;
    r->cap       = 0U;
    r->pcm_bytes = 0U;
    r->preroll_n = 0U;
    r->overflow  = false;

    if (buf == NULL || cap <= VOICE_REC_WAV_HEADER_BYTES) {
        return APP_ERR_INVALID_ARG;
    }

    r->buf = buf;
    r->cap = cap;
    return APP_OK;
}

app_err_t voice_rec_seed_preroll(voice_rec_t *r, const int16_t *preroll, size_t samples)
{
    if (r == NULL || r->buf == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (preroll == NULL || samples == 0U) {
        /* 没有预录不是错误：唤醒词刚好在句首、或缓冲还没填满时都可能为 0 */
        r->preroll_n = 0U;
        return APP_OK;
    }

    if (samples > (size_t)APP_VOICE_PREROLL_SAMPLES) {
        /* 只留最新的 300ms：离起音最近的才是句首 */
        preroll += (samples - (size_t)APP_VOICE_PREROLL_SAMPLES);
        samples = (size_t)APP_VOICE_PREROLL_SAMPLES;
    }
    const size_t max_samples = pcm_limit(r) / sizeof(int16_t);
    if (samples > max_samples) {
        /* 只有「容积极小」或「10s 上限小于 300ms」时才会发生，配置错误，不是运行期状态 */
        samples = max_samples;
    }

    memcpy(r->buf + VOICE_REC_WAV_HEADER_BYTES, preroll, samples * sizeof(int16_t));
    r->pcm_bytes = samples * sizeof(int16_t);
    r->preroll_n = (uint16_t)samples;
    return APP_OK;
}

app_err_t voice_rec_append(voice_rec_t *r, const int16_t *pcm, size_t samples)
{
    if (r == NULL || r->buf == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (pcm == NULL || samples == 0U) {
        return APP_ERR_INVALID_ARG;
    }

    const size_t bytes = samples * sizeof(int16_t);
    if (r->pcm_bytes + bytes > pcm_limit(r)) {
        /* 10s 已满或缓冲满：整段拒绝并留痕。不写半段 —— 半段的时长与状态机
         * 记的时长对不上，上行侧（后端按 WAV 长度算 audio_ms）根本无从校验 */
        r->overflow = true;
        return APP_ERR_NO_SPACE;
    }

    memcpy(r->buf + VOICE_REC_WAV_HEADER_BYTES + r->pcm_bytes, pcm, bytes);
    r->pcm_bytes += bytes;
    return APP_OK;
}

size_t voice_rec_finish(voice_rec_t *r)
{
    if (r == NULL || r->buf == NULL || r->pcm_bytes == 0U) {
        return 0U;
    }
    /* RIFF 块长度 = 总长 - 8 = 36 + pcm_bytes */
    const uint32_t riff_size = (uint32_t)(36U + r->pcm_bytes);
    const uint32_t data_size = (uint32_t)r->pcm_bytes;

    uint8_t *h = r->buf;
    memcpy(h + 0, "RIFF", 4);
    put_u32le(h + 4, riff_size);
    memcpy(h + 8, "WAVE", 4);
    /* fmt 子块：16 字节，PCM = 1 */
    memcpy(h + 12, "fmt ", 4);
    put_u32le(h + 16, 16U);
    put_u16le(h + 20, 1U);
    put_u16le(h + 22, (uint16_t)REC_CHANNELS);
    put_u32le(h + 24, (uint32_t)REC_RATE_HZ);
    put_u32le(h + 28, (uint32_t)REC_BYTE_RATE);
    put_u16le(h + 32, (uint16_t)REC_BLOCK_ALIGN);
    put_u16le(h + 34, (uint16_t)REC_BITS_PER_SAMPLE);
    /* data 子块 */
    memcpy(h + 36, "data", 4);
    put_u32le(h + 40, data_size);

    return VOICE_REC_WAV_HEADER_BYTES + r->pcm_bytes;
}

uint32_t voice_rec_duration_ms(const voice_rec_t *r)
{
    if (r == NULL) {
        return 0U;
    }
    return (uint32_t)(r->pcm_bytes / REC_BYTES_PER_MS);
}
