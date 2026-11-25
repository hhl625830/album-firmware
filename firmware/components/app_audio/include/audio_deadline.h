/**
 * audio_deadline.h — 音频帧节拍期限看门狗（纯逻辑，host 可测）
 *
 * 为什么需要它：TWDT（10s）只能证明任务「还活着」，证明不了「没迟到」。audio_in
 * 每 20ms 读一帧，若抖动超 ±2ms 但任务没卡死，看门狗纹丝不动，用户却已经听到断音。
 * 本模块把「迟到的帧」变成可计数、可降级、可进遥测的硬约束 —— 与 TWDT 互补：
 *   - TWDT 抓「卡死」（任务整体停止喂狗）；
 *   - 本模块抓「迟到」（任务在跑，但帧节拍漂了）。
 *
 * 为什么单独一个 .c、且不含任何 esp 头：与 audio_pcm.c 同理 —— 判定逻辑是
 * 「最需要穷举测试」的部分（warmup / 降级 / 恢复 / 时间戳回绕这些边界只能靠单元测试
 * 兜住），拆成纯 libc 翻译单元后 `cc + ASan` 直接跑（t_audio_deadline.c）。
 *
 * 时间戳由调用方传入（真机用 esp_timer_get_time()，微秒），本模块只做纯判定，
 * 不碰任何硬件时钟 —— 这样 host 测试能用可复算的假时间序列逐帧对账。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /** 期望帧间隔（微秒）。真机 16kHz/20ms 帧 = 20000。取 0 表示「未启用判定」：
     *  observe 只记录基准、永不判违规（cfg 传 NULL 时即落到这个哨兵值） */
    uint32_t expect_us;
    /** 容差（微秒）。±tol 之内算正常，真机取 2000（±2ms）。必须 < expect_us */
    uint32_t tol_us;
    /** 起振 / 重同步后跳过的帧数（不判定，只推进基准） */
    uint32_t warmup_frames;
    /** 连续违规达到该帧数 → 进入降级。>= 1（0 表示第一帧违规即降级） */
    uint32_t degrade_after;
    /** 连续正常达到该帧数 → 解除降级。避免单帧毛刺反复翻转 */
    uint32_t recover_after;
} audio_deadline_cfg_t;

typedef struct {
    audio_deadline_cfg_t cfg;   /* 完整配置副本（observe / resync 都要读它） */

    bool     has_prev;          /* 是否已有上一帧基准 */
    uint64_t prev_us;           /* 上一帧时间戳（微秒） */
    uint32_t warmup_left;       /* 剩余 warmup 帧数 */

    /* ---- 累计遥测（单调递增，resync 不清零） ---- */
    uint32_t violations;        /* 累计违规帧数 = late_count + early_count */
    uint32_t late_count;        /* 累计迟到帧（间隔 > expect+tol） */
    uint32_t early_count;       /* 累计早到帧（间隔 < expect-tol） */

    /* ---- 当前一轮判定（resync 清零） ---- */
    uint32_t consecutive_violations;
    uint32_t consecutive_ok;
    bool     degraded;          /* 当前是否处于降级态 */
} audio_deadline_t;

/** 初始化 / 归零。cfg 为 NULL 时按全零配置（不判定，仅记录基准） */
void audio_deadline_init(audio_deadline_t *d, const audio_deadline_cfg_t *cfg);

/**
 * 喂入一帧的时间戳（微秒），返回当前是否处于降级态。
 *
 * 语义：首帧只建立基准；warmup 阶段只推进基准不判定；之后每帧算间隔，
 * 超容差计违规，连续违规达 degrade_after 置降级，连续正常达 recover_after 解除。
 */
bool audio_deadline_observe(audio_deadline_t *d, uint64_t now_us);

/**
 * 重同步：丢弃当前基准，重新走 warmup。用于「停读再读」的边界 —— 开麦 / 读失败
 * 恢复 / 换采样格式。累计遥测（violations / late / early）保留，只有本轮判定清零，
 * 否则下一次 read 会把「停了 50ms」误判成一次迟到。
 */
void audio_deadline_resync(audio_deadline_t *d);

#ifdef __cplusplus
}
#endif
