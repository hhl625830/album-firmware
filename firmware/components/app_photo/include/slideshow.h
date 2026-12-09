/**
 * slideshow.h — 低频轮播策略（V1.3 T04 / A05 固件侧，纯逻辑，host 可断言）
 *
 * 纪律：排序在云端（display_config.album.playlist），设备只做三件事——
 *   1. 低频节拍（默认间隔常量在这里，见下方 G07 注释）；
 *   2. 用户手动操作抢占（点选 / 翻页 / 配对 / OTA）：立刻重置节拍，不覆盖用户选择；
 *   3. 免打扰分支：只抑制自动换图，不动已缓存内容，也不切场景。
 *
 * 本模块不读时钟、不碰屏、不产生命令、不 ack、不分配。调用方注入 now_ms 与三个布尔。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 骨架占位值（**非标定结论**）。
 *
 * G07：轮播低频时长须由固件 + QA 真机实测（长辈可及性 + 手动操作不覆盖 +
 * 断网轮播不中断）后写回本常量，并注明真机机型与标定日期。当前值仅供编译与
 * host 断言使用，未做真机标定，不得在验收材料里写成「已标定」。
 *
 * 2026-12-09 状态：自动换图已真正接线（此前 SLIDESHOW_ADVANCE 只打日志、不换图），
 * 真机三档实测准点（15s / 30s / 60s，抖动 ≤0.8s，断网不漂移）。三项判据中
 * 「手动不覆盖」「断网继续」已有真机证据，仅剩「长辈来得及看清」需人眼判定，
 * 判定并署名后方可写回本常量。原始时间戳见
 * firmware/test/fixtures/slideshow-evidence-20261209.json。
 * 云端 display_config.slideshow.interval_ms 非 0 时覆盖本值（并做范围夹紧）。
 */
#define SLIDESHOW_INTERVAL_MS  30000U  /* 待 T04 真机标定，G07；非标定结论 */
#define SLIDESHOW_MIN_MS       1000U
#define SLIDESHOW_MAX_MS       600000U

typedef enum {
    SLIDESHOW_HOLD_QUIET = 0, /**< 免打扰：只缓存、不换图、不切场景 */
    SLIDESHOW_HOLD_BUSY,      /**< 用户操作中：手动优先，节拍重置，不覆盖正文 */
    SLIDESHOW_HOLD_MANUAL,    /**< 本拍收到手动操作：记录并重置节拍 */
    SLIDESHOW_WAIT,           /**< 未到节拍，什么都不做 */
    SLIDESHOW_ADVANCE         /**< 到点：调用方取 playlist 下一张上屏 */
} slideshow_action_t;

typedef struct {
    uint32_t interval_ms;      /**< 生效间隔（非 0） */
    uint32_t last_advance_ms;  /**< 上一次自动换图时刻 */
    uint32_t last_user_ms;     /**< 最近一次用户手动操作时刻 */
    bool     started;
} slideshow_t;

/** 云端值 → 生效值：0 用骨架常量，非零夹紧到 [MIN, MAX]。 */
uint32_t slideshow_effective_interval(uint32_t cloud_interval_ms);

/** 用生效间隔初始化；传 0 等价于传 SLIDESHOW_INTERVAL_MS。 */
void slideshow_init(slideshow_t *s, uint32_t interval_ms);

/**
 * 一次节拍判定。
 * @param user_action true=本拍有手动操作（点选/翻页/配对/音量按键）
 * @param quiet       true=免打扰时段
 * @param busy        true=用户正在操作（配对/OTA/确认弹窗）
 *
 * 优先级：user_action > busy > quiet > 时间到。返回 HOLD_* 时不换图。
 */
slideshow_action_t slideshow_update(slideshow_t *s, uint32_t now_ms,
                                    bool user_action, bool quiet, bool busy);

/** 用户手动抢占后，距下一次自动换图还剩多少毫秒（饱和到 0）。 */
uint32_t slideshow_ms_to_next(const slideshow_t *s, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
