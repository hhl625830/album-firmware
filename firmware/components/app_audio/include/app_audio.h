/**
 * app_audio.h — 音频硬件契约（开发文档 §1.2 / 方案文档音频 P0 契约）
 *
 * SoC = I2S Master，ES8389 = Slave；数据格式是标准 I2S（std-in/std-out，非 TDM），
 * slot 掩码与通道映射由 BSP 固化。冻结格式：16kHz / 16bit / mono / 20ms 帧（640B），
 * 环形缓冲 16 帧。麦克风默认硬关，只有 voice 域显式打开才出音频。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_AUDIO_RATE_HZ        16000U
#define APP_AUDIO_FRAME_MS       20U
/** 每通道每帧 320 samples（16000 Hz × 20 ms） */
#define APP_AUDIO_FRAME_SAMPLES  320U
/**
 * 采集固定 2 通道（左/右双模拟 MIC）。
 *
 * 不能用 1 通道：ES8389 每帧实际送出两个槽，而 I2S 若按单槽打开就只截其中一半，
 * 读回来的是错位后的残值 —— 真机实测双通道 rms ≈ 11400，同一声源下单通道只有
 * ~50（差 46dB），表现为「麦克风好像能听见，但小得离谱」。
 */
#define APP_AUDIO_CHANNELS       2U
#define APP_AUDIO_FRAME_BYTES    640U  /* 单通道 20ms 字节数（AFE 输出格式） */
#define APP_AUDIO_RING_FRAMES    16U
#define APP_AUDIO_RING_MS        (APP_AUDIO_FRAME_MS * APP_AUDIO_RING_FRAMES)

/** 采集帧：交织的 2×320 samples = 1280B */
#define APP_AUDIO_FRAME_SAMPLES_2CH (APP_AUDIO_FRAME_SAMPLES * APP_AUDIO_CHANNELS)
#define APP_AUDIO_FRAME_BYTES_2CH   (APP_AUDIO_FRAME_SAMPLES_2CH * 2U)

/**
 * 单声道化策略（三选一）。`audio_read_frame_mono()` 与 `audio_pcm_downmix()` 共用这一套取值。
 *
 * 为什么是宏 + `#ifndef` 而不是常量参数：哪一路是主麦**只能由真机确认**
 * （`audio_mic_scan()` 逐路打 rms，见设计 §9.1 Q1 —— 仓库里至今没有那份真机记录）。
 * 确认之后改这一个数字（或构建时 `-DAPP_AUDIO_MONO_SLOT=...`），不用碰任何调用点。
 */
#define APP_AUDIO_MONO_SLOT0 0U /* 交织偶数下标（I2S 第 1 个 slot） */
#define APP_AUDIO_MONO_SLOT1 1U /* 交织奇数下标（I2S 第 2 个 slot） */
#define APP_AUDIO_MONO_AVG \
    2U /* 双麦平均：两路相关性差时能救回 3dB，相关性好时无副作用（也可能相位相消，见 R6） */

#ifndef APP_AUDIO_MONO_SLOT
/** 默认 SLOT0（设计 R6：默认不平均，避免双麦相位抵消把信号做差） */
#define APP_AUDIO_MONO_SLOT APP_AUDIO_MONO_SLOT0
#endif
/** 单声道帧长（样本）= 每通道每帧样本数 */
#define APP_AUDIO_MONO_SAMPLES APP_AUDIO_FRAME_SAMPLES

/**
 * 把 2 通道交织帧降成单声道（纯函数，定义在 audio_pcm.c —— 那个文件不含任何 esp 头，
 * 因此 host 单测能用 `cc + ASan` 直接穷举三种模式）。
 *
 * `mode` 取 APP_AUDIO_MONO_SLOT0 / SLOT1 / AVG，其它值按 SLOT0 处理（宁可唤醒率差点，
 * 也不能因为宏写错就读越界）。`mono` 与 `interleaved2ch` 可以就地重叠。
 */
void audio_pcm_downmix(const int16_t *interleaved2ch, size_t frames, uint8_t mode, int16_t *mono);

app_err_t audio_init(void);

/* 先关麦再出声：播放期间麦克风若开启必须与播放同源做 AEC reference */
app_err_t audio_play_pcm(const int16_t *pcm, size_t samples, uint32_t timeout_ms);
app_err_t audio_play_stop(void);

/**
 * 取一帧（20ms，2×320 samples 交织 = 1280B，cap_samples 至少 640）。
 * 超时由调用方决定是否记为 EV_AUDIO_OVERFLOW。
 * 左声道在偶数下标、右声道在奇数下标 —— 与 I2S 交织顺序一致，拆路由调用方做。
 */
app_err_t audio_read_frame(int16_t *buf, size_t cap_samples, size_t *got_samples, uint32_t timeout_ms);

/**
 * 取一帧并降成单声道（20ms，320 samples = 640B，cap_samples 至少 320）。
 *
 * 这是**唯一**的单声道读取路径：voice 热路径、控制台 `mic level`、以后任何只要
 * 单声道的消费者都调它。降混策略由 `APP_AUDIO_MONO_SLOT` 一个宏决定（slot0 / slot1 / 平均），
 * 所以「换一路麦」不需要改任何调用点，也不会出现两处各写一遍降混然后慢慢漂移。
 *
 * 与 `audio_read_frame()` 的分工：那个交出原始 2 路交织帧（1300B），给需要看每一路的
 * 场景用（`audio_mic_scan` 的逐路 rms）；本函数只用一块静态 scratch，不要求调用方
 * 准备交织缓冲。
 */
app_err_t audio_read_frame_mono(int16_t *buf, size_t cap_samples, size_t *got_samples,
                                uint32_t timeout_ms);

app_err_t audio_mic_enable(bool enable);
app_err_t audio_set_volume(uint8_t percent);
bool      audio_mic_enabled(void);

/** 采集环缓冲当前帧数（0~APP_AUDIO_RING_FRAMES）。只读，供遥测读稳态水位 */
uint32_t audio_ring_depth(void);

/**
 * 帧节拍期限看门狗的遥测快照（供 telemetry 读）。任一指针可传 NULL 表示不取。
 *
 * 无锁读：这些字段由 audio_in 任务（CPU1）单写，本函数在 CPU0 遥测任务里读。
 * 32 位对齐读在 RV32 上是原子的，不会撕裂；值可能滞后一帧，遥测场景可接受。
 */
void audio_deadline_stats(uint32_t *violations, uint32_t *late_count, uint32_t *early_count,
                          bool *degraded);

/**
 * 多通道自检（调试入口，不参与业务链路）。
 *
 * 存在的理由：`slot_mask` 只说明「读了哪几个 slot」，不说明「那几个 slot 上接的是
 * 哪只麦克风」。板级有 4 个 ADC 通道（`adc_channel_mask="0111"`，NA/RE/FR/FL），
 * 而 mono 打开时取的是 slot 0 —— 它到底是主麦、参考通道还是空闲通道，只有把每一路
 * 单独算一次电平才能确定。接 AFE 之前必须知道这件事，否则「唤醒率低」会被误判成
 * 唤醒词模型问题。
 *
 * `channel` 取 1~APP_AUDIO_MAX_CHANNEL，`rms_out` 至少 `channel` 个元素。
 * 扫描期间会暂停 audio_in 任务的采集（它等 `s_mic_on=false`），结束后恢复原状态。
 */
#define APP_AUDIO_MAX_CHANNEL 4U
app_err_t audio_mic_scan(uint8_t channel, uint32_t duration_ms, uint32_t *rms_out);

#ifdef __cplusplus
}
#endif
