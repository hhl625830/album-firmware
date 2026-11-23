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

    /* 整组居中，而不是从 x=0 起排。
     *
     * 格宽固定 160（= L2 缩略图原生尺寸，1:1 贴图，不缩放不重采样），但**起点**随
     * 本页张数走：5 张 x0=0（与旧行为完全一致）、4 张 80、3 张 160、2 张 240。
     *
     * 真机照片上的问题：3 张结果时格子贴在左边 0..480，右边 320px 直接透出主照片，
     * 读起来像「三块图贴在照片左下角」，而不是「一条有三个可选项的候选条」。
     * 旧的左对齐只在「正好 5 格」时成立，而 5 格只是 count 的一个特例。
     *
     * 注意相邻格仍然严丝合缝（x 差正好 cell_w）：缝是**画**出来的（display 侧
     * 1px 描边），不是几何留出来的。命中区间若真留 2px 空档，手指落在那 2px
     * 上就变成「点了没反应」—— 比两张图粘在一起更难解释。 */
    const int16_t x0 = (int16_t)((screen_w - (int16_t)s.per_page * cell_w) / 2);

    for (uint8_t i = 0; i < s.per_page; i++) {
        s.cell[i].x = (int16_t)(x0 + i * cell_w);
        s.cell[i].y = s.strip_y;
        s.cell[i].w = cell_w;
        s.cell[i].h = cell_h;
    }
    return s;
}

int cand_strip_hit(const cand_strip_t *s, int16_t x, int16_t y)
{
    if (s == NULL || !s->visible || s->per_page == 0U) {
        return -1;
    }
    if (x < 0 || y < 0) {
        return -1;
    }

    /*
     * 必须逐格比 cell[] 的实际矩形，不能用 `x / cell_w`。
     *
     * 曾经是 `idx = x / cell_w`，在「从 x=0 起排」的旧布局下碰巧正确；
     * 改成整组居中（3 张 x0=160）之后，点第 3 格 (480..639) 算出来是
     * 480/160 = 3 >= per_page，直接判未命中 —— 屏上条子明明画着，
     * 用户点右边三格却毫无反应，只看到条子把照片挤了一下。
     *
     * 遍历 cell[] 还有个结构性好处：命中矩形**就是**绘制矩形，同一个数组，
     * 以后布局再怎么改都不可能「画在这儿、点在那儿」。
     */
    for (uint8_t i = 0; i < s->per_page; i++) {
        const cand_rect_t *c = &s->cell[i];
        if (c->w <= 0 || c->h <= 0) {
            continue;
        }
        if (x >= c->x && x < (int16_t)(c->x + c->w) &&
            y >= c->y && y < (int16_t)(c->y + c->h)) {
            return (int)s->first + (int)i;
        }
    }
    /* 条带内但落在格子之外（末页右侧空白、格间描边）：一律未命中，
     * 不能顺延到不存在的格子 */
    return -1;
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
