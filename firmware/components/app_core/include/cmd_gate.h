/**
 * cmd_gate.h — 命令准入闸门（技术方案 §4.5 命令通道 / 开发文档 §4.4）
 *
 * 设备收到命令后必须过两道闸，缺一条就会出用户可见的错：
 *   1. generation 单调：回退的命令直接丢（网络乱序、云端重投、MQTT 保留消息都会造成回退）；
 *   2. command_id 去重：同一条命令重复投递只执行一次（ack 丢失时云端必然重投）。
 *
 * 为什么不用「记住最后一个 command_id」：pending 一次最多下发 20 条，
 * 用单个变量去重会把这一批里的前 19 条当成重复。
 *
 * **为什么归 app_core 而不是 app_mqtt**：准入的语义是「这条命令要不要执行」，
 * 它必须由**唯一执行者**（`app_photo` 的轮询链路）自己持有。MQTT 本期只是
 * 「立即拉一次」的加速通知，一条 MQTT 消息不代表命令已到，若在 MQTT 侧准入，
 * 就会出现两条准入路径、两个 floor，两边判出不同结论。放进 app_core 是因为
 * 执行者（app_photo）与将来的加速器（app_mqtt）都依赖它，而 app_core 不依赖任何 app_*。
 *
 * **为什么 admit 与 forget 成对**：admit 是「准予执行」而不是「已执行」。命令被
 * 准予后如果因为断网放弃执行（不 ack，留给下一轮重试），必须把它从窗口移出 ——
 * 否则下一轮同一条命令会被判成 DUP，走「补 ack 止重投」分支被**静默吞掉**：
 * 用户在手机上看到「已排队」，相框永远不换图，且这条命令再也回不来。
 *
 * 本文件不依赖任何 ESP-IDF / FreeRTOS 头文件，host 可单测（infra/ci/check_fw_host.sh）。
 * 线程约束：只允许命令执行任务单线程调用，因此内部无锁（加锁反而给实时域留隐患）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CMD_GATE_WINDOW      8U   /* 记住最近 8 条的 command_id，覆盖 pending 单批常见规模 */
#define CMD_GATE_ID_MAX      40U  /* uuid 36 + NUL；更长的 id 视为非法（拒绝比截断安全） */

typedef enum {
    CMD_GATE_ACCEPT = 0, /* 新命令，已记入窗口，可以执行 */
    CMD_GATE_DUP,        /* command_id 已执行过，直接丢弃（应照常 ack，避免云端反复重投） */
    CMD_GATE_STALE,      /* generation 回退，丢弃并记日志（同样要 ack） */
    CMD_GATE_INVALID     /* 参数非法（空 id / 超长 id） */
} cmd_gate_result_t;

void cmd_gate_reset(void);

/**
 * 准入判定。ACCEPT 之后 generation 已推进、command_id 已入窗口；
 * 其余结果不改变内部状态（DUP/STALE 重放仍然得到同样结果）。
 */
cmd_gate_result_t cmd_gate_admit(uint64_t generation, const char *command_id);

/**
 * 撤销一次 ACCEPT：把该 id 移出窗口，表示「准予过但没执行」。
 *
 * 只用于「放弃了执行且没有 ack」这一条路径（断网、超时、设备重启前）。
 * generation floor **不回退**：floor 记的是「这台设备见过的最新代次」，
 * 是个既成事实；回退它会让一条已被取代的旧命令重新变成可执行。
 * 未在窗口内的 id 调用本函数是安全的空操作。
 */
void cmd_gate_forget(const char *command_id);

/** 已接受过的最大 generation；用于 ack 与日志对账 */
uint64_t cmd_gate_floor(void);

/** 该 command_id 是否在窗口内（用于 ack 后核对，不做准入） */
bool cmd_gate_seen(const char *command_id);

uint8_t cmd_gate_window_count(void);

#ifdef __cplusplus
}
#endif
