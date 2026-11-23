/**
 * cand_layout.h — 候选缩略图条的几何与命中（纯逻辑）
 *
 * 产品要求「RESULT（1/5/9 张，可翻页点选）」。这张条子必须由**同一个人**算：
 * display 拿它决定画在哪儿，touch 拿它判断手指点到了第几张。两处各算一遍就会
 * 出现「画在 160 宽的格子里、命中却按 150 判」这类经典错位，而且只在真机上发现。
 *
 * 为什么在 app_core 而不在 app_display：分层表里 `app_touch` 只能依赖 `app_core`，
 * 放在 display 就等于让 touch 抄一遍常量。这块是 display 与 touch 的共享契约，
 * 归属只能是它们唯一的公共祖先。
 *
 * 布局（800×480）：
 *
 *   ┌──────────────────────────────┐
 *   │                              │
 *   │          照片 / 占位          │  上 384px
 *   │                              │
 *   ├────┬────┬────┬────┬──────────┤
 *   │ 0  │ 1  │ 2  │ 3  │    4     │  底部条 96px，每格 160×96
 *   └────┴────┴────┴────┴──────────┘
 *
 * 160×96 正好是 L2 缩略图的 5:3，5 格 × 160 = 800 整除、无间隙无缩放 ——
 * 这是选 5 而不是 3 或 9 的原因（9 张分两页）。
 *
 * 不足 5 格时**整组居中**（4 张 x0=80、3 张 160、2 张 240），格宽不变。
 * 左对齐版本在真机上读成「几块图贴在照片左下角」，右侧空出来的那片直接透出主照片。
 *
 * 单张结果不画条：命中直接全屏展示，屏幕上出现一条只有一个格子的条子只会让人以为能点。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_cand.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 每页格数。真正的定义在 app_cand.h（它同时决定页码语义），此处只保留布局侧的别名 */
#define CAND_PER_PAGE APP_CAND_PER_PAGE

/**
 * 本产品的面板逻辑分辨率。几何本身接受屏幕参数（便于 host 上用别的尺寸断言），
 * 但 display 与 touch 在真机上必须传同一对值 —— 所以公共的一份放在这里，
 * 让两边都没有机会各写一个 800×480。
 */
#define CAND_PANEL_W 800
#define CAND_PANEL_H 480

/** 滑动翻页的最小水平位移。小于它按"手指抖"处理 */
#define CAND_SWIPE_MIN_PX 48

typedef struct {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
} cand_rect_t;

typedef struct {
    uint8_t     count;   /* 总候选数，0..APP_SEARCH_MAX */
    uint8_t     pages;   /* 总页数；count<=1 时为 0（无条） */
    uint8_t     page;    /* 当前页（已 clamp 到合法范围） */
    uint8_t     first;   /* 本页首张在总列表中的下标 */
    uint8_t     per_page;/* 本页张数 */
    bool        visible; /* 是否画条 */
    int16_t     strip_y; /* 条带上边界 */
    int16_t     cell_w;
    int16_t     cell_h;
    cand_rect_t cell[CAND_PER_PAGE]; /* 仅前 per_page 个有效，其余全 0 */
} cand_strip_t;

/**
 * 算出某一页的布局。
 *
 * `page` 越界会被 clamp 到最后/第一页，不返回错误码：调用方是每帧渲染与触摸回调，
 * 让它有机会拿到非法页码本就是调用方的 bug，这里兜住比崩掉好。
 */
cand_strip_t cand_strip_layout(uint8_t count, uint8_t page,
                               int16_t screen_w, int16_t screen_h);

/**
 * 命中测试，返回**总列表下标**（不是页内下标），未命中返回 -1。
 *
 * 半开区间：[x, x+w) × [y, y+h)。恰好落在相邻两格的分界线上算右边那一格，
 * 落在条带外（照片区）或本页不存在的格子上都返回 -1。
 */
int cand_strip_hit(const cand_strip_t *s, int16_t x, int16_t y);

/** 翻页（不循环），返回 clamp 后的页码 */
uint8_t cand_strip_page_next(const cand_strip_t *s);
uint8_t cand_strip_page_prev(const cand_strip_t *s);

/** 某个总下标落在第几页 —— 程序化选中某张时用来决定跳到哪一页 */
static inline uint8_t cand_page_of_index(uint8_t index)
{
    return app_cand_page_of_index(index);
}

/** 总页数；count<=1 时为 0。与 app_cand_page_count() 同一个算式，不会各自漂移 */
static inline uint8_t cand_page_count(uint8_t count)
{
    return app_cand_pages_of(count);
}

#ifdef __cplusplus
}
#endif
