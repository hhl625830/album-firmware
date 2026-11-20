/**
 * cand_layout.c — 候选条几何实现
 *
 * 全是算术：不读屏幕、不查表、不分配。屏幕尺寸由调用方传入，只为让 host 上能
 * 用 800×480 断言。
 */
#include "cand_layout.h"

#include <string.h>

cand_strip_t cand_strip_layout(uint8_t count, uint8_t page,
                               int16_t screen_w, int16_t screen_h)
{
    cand_strip_t s;
    memset(&s, 0, sizeof(s));
    s.count = count;

    const uint8_t pages = cand_page_count(count);
    s.pages = pages;
    if (pages == 0U) {
        return s; /* 无条：page/first/per_page 全 0，visible=false */
    }

    /* 页码 clamp：越界不报错，落到最近的有效页 */
    if (page >= pages) {
        page = (uint8_t)(pages - 1U);
    }
    s.page = page;
    s.first = (uint8_t)(page * CAND_PER_PAGE);
    s.per_page = (uint8_t)((count - s.first > CAND_PER_PAGE) ? CAND_PER_PAGE
                                                             : (count - s.first));

    /* 格宽来自屏幕宽度整除；格高按 5:3 反推，正好等于 L2 缩略图比例 */
    const int16_t cell_w = (int16_t)(screen_w / CAND_PER_PAGE);
    const int16_t cell_h = (int16_t)(cell_w * 3 / 5);
    s.cell_w = cell_w;
    s.cell_h = cell_h;
    s.strip_y = (int16_t)(screen_h - cell_h);
    s.visible = true;

    for (uint8_t i = 0; i < s.per_page; i++) {
        s.cell[i].x = (int16_t)(i * cell_w);
        s.cell[i].y = s.strip_y;
        s.cell[i].w = cell_w;
        s.cell[i].h = cell_h;
    }
    return s;
}

int cand_strip_hit(const cand_strip_t *s, int16_t x, int16_t y)
{
    if (s == NULL || !s->visible || s->per_page == 0U || s->cell_w <= 0) {
        return -1;
    }
    if (x < 0 || y < 0) {
        return -1;
    }
    /* 条带外（照片区）不算命中：手指在那儿滑动是在翻照片，不是选候选 */
    if (y < s->strip_y || y >= (int16_t)(s->strip_y + s->cell_h)) {
        return -1;
    }

    const int idx = (int)(x / s->cell_w);
    /* 最后一页不满 5 格：右侧空白区域必须判未命中，不能顺延到不存在的格子 */
    if (idx < 0 || idx >= (int)s->per_page) {
        return -1;
    }
    return (int)s->first + idx;
}

uint8_t cand_strip_page_next(const cand_strip_t *s)
{
    if (s == NULL || s->pages == 0U) {
        return 0U;
    }
    return (uint8_t)((s->page + 1U < s->pages) ? (s->page + 1U) : s->page);
}

uint8_t cand_strip_page_prev(const cand_strip_t *s)
{
    if (s == NULL || s->pages == 0U) {
        return 0U;
    }
    return (uint8_t)((s->page > 0U) ? (s->page - 1U) : 0U);
}
