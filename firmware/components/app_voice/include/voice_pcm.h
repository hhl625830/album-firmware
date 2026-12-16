/**
 * voice_pcm.h — carry 累加器 + 单声道电平（纯逻辑，host 可测）
 *
 * 本模块只管一件事：**把 20ms 的采集帧重排成 AFE 要的帧，并且一个样本都不许丢**。
 * 降混（2 路交织 → 1 路）不在这里 —— 那是采集格式的用法，住在 `app_audio`：
 * `audio_read_frame_mono()` + `audio_pcm_downmix()` 一处决定、一处实现，voice 只消费结果。
 * 这样「换一路麦」只改一个宏，不会出现两份降混实现慢慢漂移。
 *
 * 【AEC 回采，2026-12-16】AFE 输入已改成 "MR"（主麦 M + 播放参考 R），
 * carry 现在攒的是**交织的两路**（偶数下标 M、奇数下标 R）。`voice_aec_interleave()`
 * 把采集侧给的两块单声道帧拼成这一路交织流；喂给 AFE 的长度由
 * `get_feed_chunksize()` 给出（每通道 512，实际喂 2×512 个 int16）。
 *
 * carry 的常数关系（写死在注释里，因为它是**推导**不是经验值）：
 *   采集帧 320 样本 / 20ms，AFE 帧 512 样本 / 32ms。
 *   lcm(320, 512) = 2560 → **8 帧进、5 帧出**，160ms 恰好闭合一次，长期零漂移。
 *   任何一侧改帧长（比如采集改 32ms）都会让这段静默失效：不会报错，只会持续丢样本
 *   或饿死 AFE，而表现是「词尾被吃掉一个字」。改之前先读这段。
 *
 * 只依赖 libc 与 app_voice.h 的常数，不 include 任何 FreeRTOS / esp 头。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "app_voice.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 一帧 PCM 的均方根（安静度 / 电平的唯一判据）。
 *
 * 留在 voice 侧而不是采集侧：它算的是**单声道业务信号**的强度，与「怎么从两路里取一路」
 * 无关。控制台 `mic level` 与降级门限（设计 R1）共用它。空输入返回 0；
 * 用 uint64 累加（320 × 32767² ≈ 3.4e11，超出 uint32）。
 */
uint32_t voice_rms(const int16_t *pcm, size_t samples);

/**
 * 把同一时隙的主麦帧与播放参考帧拼成 AFE 要求的交织流（M,R,M,R,...）。
 *
 * `mic` 与 `ref` 都是 `samples` 个样本，`out` 必须有 `2*samples` 个样本空间；
 * 不允许重叠（否则前一个 R 会踩到后一个 M）。无播放时 `ref` 是全零帧，
 * 仍必须逐帧喂 —— AEC 滤波器靠「有参考 + 有回声」这段学习，缺帧会把它当静音段。
 */
void voice_aec_interleave(const int16_t *mic, const int16_t *ref, size_t samples, int16_t *out);

/**
 * carry 累加器：把 320 样本/20ms 的采集帧重排成 AFE 要的帧（单声道 "M"）。
 *
 * 【2026-12-16 回退】曾短暂改为 "MR" 双路交织 + AEC，真机证明 AEC 模式下
 * WakeNet 推理会 NULL handle 踩内存 panic（coredump: dl_esp32p4_sr_pointwise_conv1d，
 * handle=0x0，栈损坏），而此前靠 deadline 永久暂停 wakenet 掩盖了这个崩溃、
 * 代价是语音完全无法唤醒。因 TTS 播报尚未接入、AEC 无实际收益，回退到 12-10
 * 已真机验证的单声道链路，恢复核心的「语音找照片」能力。
 *
 * 为什么不是「攒 8 帧喂 5 帧」：那样唤醒→屏显要等满 160ms（用户会感到「喊了没反应」），
 * 而且每 160ms 出现一次 ~40ms 的连续 CPU 峰值，会直接压死同核的 display(18)。
 * 本实现每来一帧就尽可能喂，附加延迟 0~40ms（均值 20ms），CPU 完全平坦。
 */
typedef struct {
    int16_t carry[APP_VOICE_CARRY_SAMPLES];
    size_t  n; /* 已缓存但还没喂出去的样本数，稳态 ∈ [0, 511] */
} voice_carry_t;

void voice_carry_reset(voice_carry_t *c);

/**
 * 追加一帧单声道样本，返回**现在可以喂的完整 chunk 数**（0 / 1 / 2）。
 *
 * `n` 是本次追加的样本数（采集帧 320），`chunk` 是 AFE 每帧样本数（"M" 时 160）。
 * 调用方随后循环 { feed(head()) ; consume(chunk) }。返回 2 只在
 * 「上一轮没 consume」或 chunk 很小时出现，正常节奏恒为 0 或 1。
 *
 * `n > 剩余空间` 时丢**最老**的样本保住最新的 —— 用户刚说的两个字永远比
 * 200ms 前的重要；这条分支正常永不触发，触发即说明调用方漏了 consume。
 */
size_t voice_carry_push(voice_carry_t *c, const int16_t *mono, size_t n, size_t chunk);

/** 下一个可喂帧的起始地址（不足 chunk 时返回 carry 起点，调用方必须先用 push 的返回值判断） */
const int16_t *voice_carry_head(const voice_carry_t *c);

/** 吃掉 chunk 个样本（把剩余样本前移） */
void voice_carry_consume(voice_carry_t *c, size_t chunk);

#ifdef __cplusplus
}
#endif
