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

/**
 * AEC 参考环的时隙数（每个时隙一帧 20ms / 320 样本单声道，共 10KB 内部 RAM）。
 * 播放任务按 20ms 绝对时隙把「正要写进 I2S TX 的那帧」存进来，采集任务按同一时隙取回，
 * 因此 M 与 R 天然同帧长、同时间基；时隙对不上就填零帧（没有播放）。
 */
#define APP_AUDIO_AEC_REF_SLOTS 16U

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

/* ---- 播放侧纯逻辑（audio_pcm.c / audio_tone.c，同样不含 esp 头，host 可测） ---- */

/**
 * 单声道帧 → 2 通道交织帧（左右同源，两个 slot 写同一个样本）。
 *
 * 为什么播放也固定 2 通道：同一颗 ES8389 / 同一个 I2S port 上采集固定 2 通道；播放与
 * 采集共用 port 时两份 fs 必须一致（采样率、channel、bits 都相同），否则 BSP 的
 * check_fs_compatible 直接判 NOT_SUPPORT，且 ES8389 DAC 的模拟输出本来就按立体声槽走。
 * `mono` 与 `interleaved2ch` 不得重叠（输出每帧 2 个样本，就地写会踩到后面的输入）。
 */
void audio_pcm_mono_to_stereo(const int16_t *mono, size_t frames, int16_t *interleaved2ch);

/**
 * 装配一帧定长双声道输出：从 `mono[0..avail_samples-1]` 取至多 `frame_samples` 个样本，
 * 展开成 `2*frame_samples` 个交织样本；不足部分**补零**（尾帧不能残留上一帧声音）。
 * 返回本帧实际消耗的源样本数。`out_interleaved2ch` 与 `mono` 不得重叠。
 */
size_t audio_pcm_pack_frame_2ch(const int16_t *mono, size_t avail_samples, size_t frame_samples,
                                int16_t *out_interleaved2ch);

/** 正弦提示音参数（纯整数相位累加 + 64 点表，幅度 ±8000 ≈ -12dBFS，不引 libm） */
#define APP_AUDIO_TONE_TABLE_LEN 64U
#define APP_AUDIO_TONE_AMP       8000
#define APP_AUDIO_TONE_MAX_HZ    5000U
#define APP_AUDIO_TONE_MAX_MS    60000U

/** ms → 样本数（16kHz 下 20ms = 320；向下取整；任一参数为 0 返回 0） */
size_t audio_tone_samples_for_ms(uint32_t ms, uint32_t rate_hz);

/**
 * 生成单声道 / 双声道交织正弦样本；`*phase_q32` 是跨帧连续的相位累加器（调用方初值置 0），
 * 所以把 1s 音拆成 50 个 20ms 帧生成与一次生成逐样本一致（播放任务按 20ms 帧喂）。
 * freq=0 → 写静音且相位不变；freq 超过 rate/3 时钳到 rate/3（64 点表每周期至少 3 点）。
 */
void audio_tone_sine_mono(int16_t *out, size_t frames, uint32_t *phase_q32, uint32_t freq_hz,
                          uint32_t rate_hz);
void audio_tone_sine_stereo(int16_t *out_interleaved2ch, size_t frames, uint32_t *phase_q32,
                            uint32_t freq_hz, uint32_t rate_hz);

/**
 * 初始化采集与播放：audio_adc 失败返回错误；audio_dac 失败**降级**（只告警，麦克风仍可用，
 * audio_play_* 返回 APP_ERR_NOT_SUPPORTED）。对应任务：audio_in（采集）+ audio_out（播放）。
 */
app_err_t audio_init(void);

/**
 * 播放一段 16kHz / 16bit / 单声道 PCM（**阻塞**直到播完 / 被 audio_play_stop 叫停 / 超时）。
 *
 * 接线：audio_out 任务（APP_TASK_AUDIO_OUT，核 1 prio 21）打开 BSP `audio_dac` 设备 →
 * I2S TX + ES8389 DAC + PA → 按 20ms 帧写 `esp_codec_dev_write` → 尾部补 6 帧静音把
 * I2S TX DMA 队列顶空 → 关 PA / codec 进入 standby。
 *
 * 「AEC 同源回采」：播放任务把每帧送进 I2S TX 前的 PCM/tone 样本按 20ms 时隙存进参考环
 * （`audio_read_frame_aec()` 按同一时隙取回），AFE 以 "MR" 交织帧消费，所以播报时不再
 * 自听自答。ES8389 的 mute/bias 是整芯片级，两个 BSP 实例同时开时由播放任务统一收尾：
 * 关 DAC 后会重建 ADC 的 bias/unmute 状态（约 70ms），这段空窗由 voice 的 carry 吸收。
 *
 * 缓冲生命周期：`pcm` 必须在函数返回前保持有效。返回时 audio_out 任务已不再读它 ——
 * 即使超时或被 stop，也是先停下当前帧再返回。
 *
 * `timeout_ms`：本次调用等待播放结束的上限；0 = 音频自然时长 + 固定余量（约 0.5s）。
 * 返回：APP_OK（播完或被 stop 正常叫停）/ APP_ERR_TIMEOUT（超时，播放已停）/
 *       APP_ERR_INVALID_ARG / APP_ERR_NOT_SUPPORTED（DAC 未就绪）/
 *       APP_ERR_BUSY（已有播放或麦克风自检占用）/ APP_ERR_CODEC（打开或写 I2S 失败）。
 */
app_err_t audio_play_pcm(const int16_t *pcm, size_t samples, uint32_t timeout_ms);

/**
 * 播放提示音（内部按帧现算正弦，不需要调用方给缓冲）。参数/返回值语义同 audio_play_pcm；
 * `freq_hz` 1..APP_AUDIO_TONE_MAX_HZ，`duration_ms` 1..APP_AUDIO_TONE_MAX_MS。
 */
app_err_t audio_play_tone(uint32_t freq_hz, uint32_t duration_ms, uint32_t timeout_ms);

/**
 * 非阻塞版提示音：只提交给 audio_out 任务，不等待播放结束。
 *
 * 给 voice 这类有 WDT 的实时任务用 —— audio_play_tone() 会阻塞到播完（200ms 以上），
 * 在 prio19 上直接等会把 20ms 采集节拍拖死。本函数只做参数校验 + 临界区提交 +
 * `app_task_notify()`，没有 vTaskDelay / 无动态分配 / 无调用方缓冲生命周期问题
 * （tone 由播放任务现算）。
 *
 * 返回 APP_OK（已排队）/ APP_ERR_BUSY（已有播放或麦克风自检占用，提示音可丢）/
 * APP_ERR_INVALID_ARG / APP_ERR_NOT_SUPPORTED（DAC 未就绪）。
 * `duration_ms` 仍受 APP_AUDIO_TONE_MAX_MS 约束；提交时的软期限 = 时长 + 0.5s。
 */
app_err_t audio_play_tone_async(uint32_t freq_hz, uint32_t duration_ms);

/**
 * 请求停止当前播放（另一个任务可调；正在阻塞的 audio_play_pcm/tone 在当前帧写完后返回
 * APP_OK）。无播放时幂等返回 APP_OK。
 */
app_err_t audio_play_stop(void);

/** 是否有播放正在处理（含已提交待开始）；voice 用它做「播放期间不重开麦」的门控 */
bool audio_play_active(void);

/** DAC 通路是否可用（audio_init 降级判定；false 时 audio_play_* 返回 NOT_SUPPORTED） */
bool audio_dac_ready(void);

/** 音量默认值（ES8389 硬件音量 0..100；BSP 官方示例用 60，这里取 70 留出 VOL+ 余量） */
#define APP_AUDIO_VOLUME_DEFAULT 70U
/** 单次播放上限 10 分钟（16000Hz × 600s），防 size_t 时长换算溢出 */
#define APP_AUDIO_PLAY_MAX_SAMPLES (APP_AUDIO_RATE_HZ * 600U)

/**
 * 设置音量 0..100（单一真源：VOL± 键、控制台、以后任何 UI 都只调它）。
 * >100 返回 APP_ERR_INVALID_ARG；DAC 未就绪返回 APP_ERR_INVALID_STATE（值仍记录，供下次
 * 播放生效）；播放中立即写硬件，写失败返回 APP_ERR_CODEC。
 */
app_err_t audio_set_volume(uint8_t percent);
uint8_t   audio_get_volume(void);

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

/**
 * 取一帧 20ms，同时交出**同一时隙**的播放参考（供 AFE "MR" 喂帧）。
 *
 * `mono` 与 `ref` 都至少 APP_AUDIO_MONO_SAMPLES 个样本；两者的时间基由
 * 20ms 绝对时隙号绑定，不靠「两个 FIFO 同时 pop」猜对齐。无播放 / 时隙对不上时
 * `ref` 全零 —— AEC 需要连续参考流，缺帧比全零帧更糟。
 * 两个输出缓冲不得重叠。超时语义同 `audio_read_frame_mono()`。
 */
app_err_t audio_read_frame_aec(int16_t *mono, int16_t *ref, size_t cap_samples, size_t *got_samples,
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
 * 扫描期间经麦克风状态机暂停 audio_in 采集并挡住 voice 重开麦（`s_scan_busy`），
 * 结束后按原状态恢复；正在播放或已有扫描时返回 APP_ERR_BUSY。
 */
#define APP_AUDIO_MAX_CHANNEL 4U
app_err_t audio_mic_scan(uint8_t channel, uint32_t duration_ms, uint32_t *rms_out);

#ifdef __cplusplus
}
#endif
