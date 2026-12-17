/**
 * photo_retry.h — 主图加载失败时的「有界重试」纯决策（host 可断言）
 *
 * 背景（2026-12-17 真机）：语音查询上行超时后回到照片页，读 SD 上的 L1 失败 ——
 *   sdmmc_cmd: allocate_dma_buf: not enough mem → diskio_sdmmc read failed
 *   → cfs_read 返回 APP_ERR_IO（photo_read_fail err=-103）
 *   → photo_view_load 返回 APP_ERR_NOT_CACHED → 屏上「照片无法显示」。
 * 这类失败是瞬时的（内部 RAM 低谷、DMA 缓冲分配不到、PSRAM 暂缺），与「图本身坏」
 * 的 APP_ERR_DECODE 不是一回事。
 *
 * app_display 的 tick 是「帧不变就提前返回」的：失败后 READY 无像素会被画成
 * 「照片无法显示」且帧已记成 READY，没有自带的重试节拍就永远停在那句话上。
 *
 * 本决策器只管三件事：要不要等一会儿再试、什么时候试、何时放弃：
 *   - 可重试错误：除 APP_ERR_DECODE 之外的一切失败（NOT_CACHED / NO_MEM / IO…）；
 *   - 每次失败排一次延时重试（PHOTO_RETRY_DELAY_MS），最多 PHOTO_RETRY_MAX 次；
 *   - 次数用尽或遇到解码错误 → 放弃（调用方画「照片无法显示」并清状态）；
 *   - 加载成功后调用 photo_retry_reset()。
 *
 * 约束：纯函数，不读时钟、不分配、不依赖 FreeRTOS/LVGL —— now_ms 由调用方给，
 * 差值用无符号回绕安全的 (int32_t) 比较。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"

#define PHOTO_RETRY_DELAY_MS 400U
#define PHOTO_RETRY_MAX      6U

typedef struct {
    uint32_t at_ms; /* 0 = 没有待办重试；否则为下次允许尝试的时刻（调用方 uptime ms） */
    uint8_t  n;     /* 已排过的重试次数；用尽后放弃 */
} photo_retry_t;

static inline void photo_retry_reset(photo_retry_t *r)
{
    if (r == NULL) {
        return;
    }
    r->at_ms = 0U;
    r->n = 0U;
}

/** 是否到点该重试（到点后保持为真，直到 on_fail 排下一次或 reset） */
static inline bool photo_retry_is_due(const photo_retry_t *r, uint32_t now_ms)
{
    if (r == NULL || r->at_ms == 0U) {
        return false;
    }
    /* now_ms 回绕也正确：到点（含等于）即真 */
    return (int32_t)(now_ms - r->at_ms) >= 0;
}

/**
 * 一次加载失败后的决策。
 *
 * @param err  photo_view_load() 的返回值（app_err_t）
 * @return true：值得再试 —— 已排下一次（now + DELAY），调用方应**保持上一帧不渲染**；
 *         false：放弃 —— 状态已清空，调用方走「照片无法显示」的终态。
 */
static inline bool photo_retry_on_fail(photo_retry_t *r, int err, uint32_t now_ms)
{
    if (r == NULL) {
        return false;
    }
    if (err == (int)APP_ERR_DECODE) {
        photo_retry_reset(r); /* 图本身解码不了：重试也一样 */
        return false;
    }
    if (r->n >= PHOTO_RETRY_MAX) {
        photo_retry_reset(r);
        return false;
    }
    r->n++;
    r->at_ms = now_ms + PHOTO_RETRY_DELAY_MS;
    if (r->at_ms == 0U) {
        r->at_ms = 1U; /* 0 是「空闲」哨兵，回绕撞上时偏 1ms */
    }
    return true;
}
