/**
 * cand_table.h — 候选表与页码的纯逻辑（无锁、无事件、无 RTOS）
 *
 * 拆出来的理由和 `cmd_exec` / `disp_policy` 一样：这里只有算术和范围判断，
 * 而「翻页翻不动」「点第 3 张拿到第 4 张」全是这类算术错了。
 * 把它们留在 `app_cand.c` 的临界区里，就只能上板才发现。
 *
 * 这一层不认识事件，也不持有全局 —— 表由调用方提供，函数只改传入的那份。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_cand.h"
#include "app_search.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    app_search_result_t res;  /* count 与 asset_id[] */
    uint8_t             page; /* 当前页（0 基）；res.count<=1 时恒为 0 */

    /*
     * 选择态：屏幕上此刻要不要出现候选条。
     *
     * 为什么它不能由 `count > 1` 直接推出来（这是上一版的错）：
     * count 是**数据**（表里还剩几张），selecting 是**意图**（用户现在要不要挑）。
     * 只用 count 判，症状是「搜过一次之后这台相框就再也不是相框了」——
     * 点选完条子不退、没人再搜它就永远遮着底部 1/5 画面，而且没有任何退出路径。
     *
     * 现在：新结果到达自动进入（≥2 张才有得挑），点选即退出但**表不动**，
     * 闲置超时退出，轻触照片召回。表是数据、态是意图，两者分开才能各自正确。
     */
    bool     selecting;
    /*
     * 计时起点：进入选择态、或最近一次挑动（翻页）的时刻，单位 ms。
     * 该由调用方把时间传进来（本层不读时钟），0 只作为「尚未开始计时」的哨兵。
     */
    uint32_t select_ms;
} cand_table_t;

/** 清空并把页码归零 */
void cand_table_reset(cand_table_t *t);

/**
 * 用一份新结果整表替换，页码复位到第 0 页。
 *
 * 页码必须复位：新一轮检索的第 0 张和第 2 页毫无关系，
 * 沿用旧页码会让用户看到一个"从中间开始"的条子。
 */
void cand_table_set(cand_table_t *t, const app_search_result_t *res);

uint8_t cand_table_count(const cand_table_t *t);

/**
 * 取第 index 张的 asset_id 到 buf（NUL 结尾）。
 * 越界或参数非法返回 false，且 buf 被置空 —— 让调用方拿到的一定是可用字符串。
 */
bool cand_table_at(const cand_table_t *t, uint8_t index, char *buf, size_t cap);

/** 总页数（count<=1 时为 0，即"没有条"） */
uint8_t cand_table_pages(const cand_table_t *t);

uint8_t cand_table_page(const cand_table_t *t);

/** 跳到第 page 页，越界 clamp 到 [0, pages-1]；没有条时恒为 0 */
void cand_table_goto(cand_table_t *t, uint8_t page);

/** 翻一页，到边界停住（不循环） */
void cand_table_next(cand_table_t *t);
void cand_table_prev(cand_table_t *t);

/* --------------------------------------------------------------- 选择态 */

/**
 * 进入选择态。候选 ≤1 张时**无效**（返回 false）：单张没有可挑的东西，
 * 直接满屏才是对的（见 cand_layout.h）。
 *
 * `now_ms` 只记入 select_ms 作为超时起点；本层不读时钟，保证纯函数可断言。
 */
bool cand_table_select_begin(cand_table_t *t, uint32_t now_ms);

/** 退出选择态。候选表、页码**都不动** —— 数据留着，轻触还能召回。 */
void cand_table_select_end(cand_table_t *t);

bool cand_table_selecting(const cand_table_t *t);

/**
 * 挑动刷新：翻页这类「还在挑」的动作会延长超时，避免用户翻到第 2 页
 * 突然被收回（手停在条款上想事情，不该被判成离开）。
 */
void cand_table_select_touch(cand_table_t *t, uint32_t now_ms);

/**
 * 超时检查。距上次挑动 ≥ `ttl_ms` 则退出选择态，返回 true 表示「这次调用刚退出」
 * —— 调用方据此知道需要重绘一帧（帧差异本身也会发现，但显式知道更好排查）。
 *
 * select_ms 为 0 时只补记时间不算超时：`cand_table_set` 里没有时间参数，
 * 第一次 poll 才是计时真正开始的地方。
 */
bool cand_table_select_expire(cand_table_t *t, uint32_t now_ms, uint32_t ttl_ms);

#ifdef __cplusplus
}
#endif
