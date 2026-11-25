/**
 * telemetry.h — 60s 遥测摘要（开发文档 §2.5 / 技术方案 §4.2 实时性可观测）
 *
 * 定位：把分散在各域的「实时性 / 稳定性」指标汇总成一条结构化日志，供云端上报与
 * 运维告警解析。它只读快照、无副作用，是各域遥测接口的唯一消费方。
 *
 * 为什么需要它：栈水位、事件丢弃、音频环水位这些数据以前只「打日志」，而日志在
 * 用户家里没人看 —— 问题爆发时手里没数据。本任务把这些指标统一成一条 event=snapshot
 * 的 k=v 日志，让「高稳定性」能真正闭环（观察 → 上报 → 告警）。
 */
#pragma once

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 创建遥测任务（任务表 APP_TASK_TELEMETRY：核 0 / 优先级 3 / 60s 周期）。
 *  重复调用返回 APP_ERR_INVALID_STATE。失败只降级（遥测不阻断主链）。 */
app_err_t telemetry_start(void);

#ifdef __cplusplus
}
#endif
