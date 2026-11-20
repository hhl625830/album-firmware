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

#ifdef __cplusplus
}
#endif
