/**
 * afe_port.h — ESP-SR AFE 的唯一封装层
 *
 * 为什么要有这一层：esp-sr 的接口是「一版一形状」的（`CONFIG_AFE_INTERFACE_V1` 之前
 * 后 `create` 的签名都不一样），而状态机与录音缓冲不应该知道这些。把 AFE 关在一个
 * 文件里，升级 esp-sr 或者换唤醒词时，改的是这里，而不是散在任务体里的十处调用。
 *
 * 【实测结论，别猜】本版本（esp-sr 2.6.x / esp32s31）的 AFE **不自己建任务**：
 * `libesp_audio_front_end.a` 与 `libesp_audio_processor.a` 的全部目标文件里都没有
 * `xTaskCreate*` 的未定义符号（`nm -u *.obj | grep xTaskCreate` 为空），只依赖
 * `xQueueSemaphoreTake`。也就是说 feed/fetch 的推理执行在**调用者**的上下文里 ——
 * 这正是 `APP_TASK_VOICE` 必须独占 prio 19、而 `audio_in` 保持 prio 22 的另一半理由：
 * AFE 的时间花在 voice 自己的栈上，不会把 I2S 采集的 20ms 节拍挤掉。
 * 因此 `check_fw_rt.sh` 第 1 条（禁止绕过任务表建任务）不会因此报红，也不需要豁免。
 *
 * 但仍然显式设置 `afe_perferred_core` / `afe_perferred_priority`：这两个参数是给
 * 「会自建 se/DSP 任务的版本与配置」用的。哪天打开 se（多麦波束成形），任务就会出现，
 * 那时它的核与优先级**必须**是核 1 / 19，否则会默默跑到核 0 去和 LVGL、WiFi 抢时间，
 * 而表现只是「唤醒偶尔慢半拍」。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "aec_tuning.h"

#ifdef __cplusplus
extern "C" {
#endif

/** AFE 一帧输出的样本数（16k 单声道 32ms = 512）与判定结果 */
typedef struct {
    const int16_t *data; /* AFE 处理后的目标通道音频（降噪+AGC 后），长度 n */
    size_t         n;    /* 样本数（不是字节数） */
    bool           speech; /* 这一帧 VAD 判为人声 */
    bool           wake;   /* 这一帧命中唤醒词 */
} afe_out_t;

/**
 * 建 AFE：输入格式 "MR"（主麦 + 播放参考），aec=true / se=false / ns=true / vad=true /
 * wakenet=true。AEC 用 SR_LOW_COST（16k 推荐）+ 4×chunk 滤波长度，覆盖约 128ms
 * 的 I2S DMA + 声音传播时延。
 *
 * 失败返回 APP_ERR_AFE（模型分区缺失、PSRAM 不足、esp-sr 建实例失败都在这里汇总，
 * 具体原因看 ERROR 日志的 `stage=` 字段）。
 */
app_err_t afe_port_init(void);

/** AFE 实例是否真的开了 AEC（控制台 `voice stat` 自检用；未 init 时返回 false） */
bool afe_port_aec_enabled(void);

/**
 * 当前生效 / 已保存的 AEC 档位。
 *
 * `get` 读的是本次开机建 AFE 时用的档位；`profile_set()` 只写 NVS，**不重建 AFE**，
 * 串口提示重启生效 —— 运行中 destroy/create 会打断 voice 任务的 feed/fetch 配比与
 * carry，风险远大于「等一次重启」。非法档位写返回 APP_ERR_INVALID_ARG。
 */
aec_profile_t afe_port_aec_profile_get(void);
aec_tuning_t  afe_port_aec_tuning_get(void);
app_err_t     afe_port_aec_profile_set(aec_profile_t profile);

/** 每次要喂多少**每通道**样本（= afe->get_feed_chunksize()）。开启 AEC 后 16k 下
 *  由 160 变为 512（AEC 帧长）；`afe_port_feed()` 实际收 2×本值个交织样本。
 *  **不写死数字**：换 esp-sr 版本时自动跟随，carry 累加器按它算 */
uint32_t afe_port_chunk_samples(void);

/**
 * 喂一帧"MR"交织数据：长度 2×chunk_samples() 个 int16，偶数下标 M、奇数下标 R。
 * 无播放时 R 必须是全零帧而不是缺帧 —— AEC 需要连续时间基。
 * 每个 feed 对应一次 fetch。返回 feed 原始字节数 >0 即成功（见 voice_feed.h）。
 */
app_err_t afe_port_feed(const int16_t *pcm);

/**
 * 取一帧处理结果。有界等待（不用 portMAX_DELAY：实时域禁止无限期阻塞，
 * 门禁第 3 条会直接拒绝）。超时返回 APP_ERR_TIMEOUT 且不动 out。
 */
app_err_t afe_port_fetch(afe_out_t *out);

/**
 * 开/关唤醒词推理。
 *
 * 只有 `vsm_should_feed_wakenet()` 为真（IDLE）时才允许开 —— 录音期继续跑 WakeNet
 * 会在用户说话时反复命中同一个词，把「说一句话」变成十次误唤醒。
 *
 * 打开时会顺带 `reset_buffer()`：上一轮结束到这一轮开始之间，环形缓冲里可能还压着
 * 几十毫秒旧音频，拿它去算唤醒等于用过期数据下判断。
 */
void afe_port_wakenet(bool on);

/**
 * 只清 AFE 内部的 FEED ringbuffer，不动 wakenet 开关。
 *
 * 为什么不能靠 afe_port_wakenet(true) 代劳：那个函数开头有
 * `if (on == s_wakenet_on) return;`，而 feed 死锁发生在 IDLE（wakenet 本就 on），
 * 重复调它会被这个短路挡住、reset_buffer 根本执行不到。
 *
 * 用途：feed 连续失败达阈值时的兜底恢复（见 voice_feed.h）。调用方随后必须
 * voice_carry_reset() 丢掉已过期的 carry，从下一帧新音频重新开始。
 */
void afe_port_reset_buffer(void);

/** 销毁实例并释放模型表。只在关机/重初始化路径调用 */
void afe_port_deinit(void);

#ifdef __cplusplus
}
#endif
