/**
 * voice_rec.h — 录音缓冲与 WAV 就地打包（纯逻辑，host 可测）
 *
 * 这块缓冲是 app_buf 在开机时从 PSRAM 取的那 320KiB（`app_buf_voice_rec()`），
 * 本模块**只记账、只写字节、不分配不释放**（实时域禁止运行期堆操作）。
 *
 * 布局（容量 320KiB，PCM 从第 44 字节开始）：
 *
 *   +----------------------+-------------------------------------------+
 *   | 0..43  WAV 头（44B） | 44 .. 44+pcm_bytes  PCM（16k/mono/16bit）  |
 *   +----------------------+-------------------------------------------+
 *
 * 为什么是「就地覆盖前 44 字节」而不是先拼一个 header 再拷 320KB：
 * 一次 320KB 的 memcpy 在 PSRAM 上要 3~5ms，而这段时间麦克风已经在录下一轮了；
 * 更要紧的是那 320KB 会在 PSRAM 里再占一块 —— 图解码、AFE、缓存索引全在抢它。
 * 头是定长 44 字节，逐字段写进去就完了，代价是 44 次字节操作。
 *
 * 为什么净容量够 10s：320KiB - 44B = 327636B ≥ 320000B（10s），两者差 2768B，
 * 正好容纳「凑满 AFE 帧的尾部对齐」，所以 `APP_VOICE_REC_PCM_MAX_BYTES` 仍然是 10.0s。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "app_voice.h"

#ifdef __cplusplus
extern "C" {
#endif

/** WAV 头长度（PCM 定长 44 字节，不含任何扩展块） */
#define VOICE_REC_WAV_HEADER_BYTES 44U

typedef struct {
    uint8_t *buf;       /* 指向 app_buf 的 320KiB；NULL = 未 begin */
    size_t   cap;       /* 缓冲总容量（含 44B 头） */
    size_t   pcm_bytes; /* 已写 PCM 字节数（不含头） */
    uint16_t preroll_n; /* 已写入的预录样本数（≤ APP_VOICE_PREROLL_SAMPLES） */
    bool     overflow;  /* 本轮出现过「写不下」的拒绝（10s 上限或缓冲满） */
} voice_rec_t;

/**
 * 开始新一轮：只归零计数，不清缓冲（320KiB memset 在 prio19 上要 1~2ms，
 * 而新一帧一定会覆盖旧数据）。`cap` 必须 > 44。
 */
app_err_t voice_rec_begin(voice_rec_t *r, uint8_t *buf, size_t cap);

/**
 * 起音时把 preroll 一次性写到缓冲头部（最老 → 最新）。
 *
 * `samples` 超长时只保留**最新**的 `APP_VOICE_PREROLL_SAMPLES` 个 —— 跟丢帧方向一致：
 * 保住离起音最近的那 300ms，那才是句首。
 */
app_err_t voice_rec_seed_preroll(voice_rec_t *r, const int16_t *preroll, size_t samples);

/**
 * 追加 PCM。超 `APP_VOICE_REC_PCM_MAX_BYTES`（10s）或缓冲满时**整段拒绝**
 * （不写半段：半段音频的时长与状态机记的时长会对不上，上行侧无从校验）。
 * 拒绝时置 `overflow = true`，返回 `APP_ERR_NO_SPACE`。
 */
app_err_t voice_rec_append(voice_rec_t *r, const int16_t *pcm, size_t samples);

/**
 * 就地写 44 字节 WAV 头，返回整包字节数（44 + pcm_bytes）。
 * 缓冲内有 PCM 时恒成功；未 begin 或空录音返回 0（调用方据此发 ERR_ASR 而不是上行）。
 */
size_t voice_rec_finish(voice_rec_t *r);

/** 已录时长（ms）。16kHz/16bit/mono = 32 字节/毫秒，整除 */
uint32_t voice_rec_duration_ms(const voice_rec_t *r);

#ifdef __cplusplus
}
#endif
