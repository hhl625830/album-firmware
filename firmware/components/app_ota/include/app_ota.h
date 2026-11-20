/**
 * app_ota.h — 升级装配（技术方案 §4.8 / 开发文档 §1.2）
 *
 * 判定与编排逻辑在 ota_sm.c（纯逻辑、host 单测）；本组件只做端口实现：
 * HTTP 取清单与分片、esp_ota 写槽、NVS 记录"有一版待确认"、开机确认。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 装配：检查双槽 → 判断是否需要开机确认 → 建 APP_TASK_OTA 任务。
 *
 * 返回 NOT_SUPPORTED 表示分区表不是 A/B 双槽（单槽没法回滚），此时升级关闭，
 * 其他功能不受影响 —— 所以调用方把它当"降级"处理，不要当启动失败。
 */
app_err_t ota_init(void);

/**
 * 是否正在升级（下载中 / 写 flash 中）。
 *
 * 语音域必须据此**停止喂 WakeNet**：擦一个扇区会关 cache 并停另一核最长约 50ms，
 * 那段时间 20ms 音频帧必然欠载，用户体感是"唤醒坏了"，而不是"正在升级"。
 */
bool ota_is_busy(void);

/** 外部催一次检查（联网事件 / 用户在小程序里点"立即检查"） */
void ota_check_now(void);

/** 当前升级进度 0~100（无升级时保持上次值） */
uint8_t ota_progress(void);

#ifdef __cplusplus
}
#endif
