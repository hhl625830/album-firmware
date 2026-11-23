/**
 * cand_table.c — 候选表算术实现
 *
 * 全部是纯函数：不读时钟、不分配、不加锁。锁在 app_cand.c 里，
 * 因为"什么时候加锁"是并发问题，"翻到第几页"不是。
 */
#include "cand_table.h"

#include <string.h>

void cand_table_reset(cand_table_t *t)
{
    if (t == NULL) {
        return;
    }
    memset(t, 0, sizeof(*t));
}

void cand_table_set(cand_table_t *t, const app_search_result_t *res)
{
    if (t == NULL) {
        return;
    }
    if (res == NULL) {
        cand_table_reset(t);
        return;
    }
    t->res = *res;
    t->page = 0;

    /* 新结果一到就进入选择态（≥2 张才有得挑）：用户刚说完「找猫」，
     * 屏幕上出现几张候选，此刻他的意图就是挑一张。
     * select_ms 留 0，由第一次 poll 补记 —— 这一层不读时钟。 */
    t->selecting = (res->count > 1U);
    t->select_ms = 0;
}

uint8_t cand_table_count(const cand_table_t *t)
{
    return (t != NULL) ? t->res.count : 0U;
}

bool cand_table_at(const cand_table_t *t, uint8_t index, char *buf, size_t cap)
{
    if (buf == NULL || cap == 0U) {
        return false;
    }
    buf[0] = '\0';
    if (t == NULL || index >= t->res.count) {
        return false;
    }

    /* 逐字节拷到 cap：id 正常就是 36 字符，但调用方给多大缓冲不归这里管，
     * 越界写比"截断"严重得多 */
    const char *src = t->res.asset_id[index];
    size_t      n = 0;
    while (n + 1U < cap && src[n] != '\0') {
        buf[n] = src[n];
        n++;
    }
    buf[n] = '\0';
    return true;
}

uint8_t cand_table_pages(const cand_table_t *t)
{
    return app_cand_pages_of(cand_table_count(t));
}

uint8_t cand_table_page(const cand_table_t *t)
{
    return (t != NULL) ? t->page : 0U;
}

void cand_table_goto(cand_table_t *t, uint8_t page)
{
    if (t == NULL) {
        return;
    }
    const uint8_t pages = cand_table_pages(t);
    if (pages == 0U) {
        t->page = 0;
    } else if (page >= pages) {
        t->page = (uint8_t)(pages - 1U);
    } else {
        t->page = page;
    }
}

void cand_table_next(cand_table_t *t)
{
    if (t == NULL) {
        return;
    }
    const uint8_t pages = cand_table_pages(t);
    if (pages > 0U && (uint8_t)(t->page + 1U) < pages) {
        t->page = (uint8_t)(t->page + 1U);
    }
}

void cand_table_prev(cand_table_t *t)
{
    if (t == NULL) {
        return;
    }
    if (t->page > 0U) {
        t->page = (uint8_t)(t->page - 1U);
    }
}

/* --------------------------------------------------------------- 选择态 */

bool cand_table_select_begin(cand_table_t *t, uint32_t now_ms)
{
    if (t == NULL) {
        return false;
    }
    if (cand_table_count(t) <= 1U) {
        /* 单张没有可挑的：允许进入只会让调用方以为「条子该出来了」，
         * 而 cand_strip_layout 对 count<=1 恒返回 visible=false，屏幕毫无变化。 */
        return false;
    }
    t->selecting = true;
    t->select_ms = now_ms;
    return true;
}

void cand_table_select_end(cand_table_t *t)
{
    if (t == NULL) {
        return;
    }
    t->selecting = false;
    t->select_ms = 0;
}

bool cand_table_selecting(const cand_table_t *t)
{
    return (t != NULL) && t->selecting;
}

void cand_table_select_touch(cand_table_t *t, uint32_t now_ms)
{
    if (t == NULL || !t->selecting) {
        return;
    }
    t->select_ms = now_ms;
}

bool cand_table_select_expire(cand_table_t *t, uint32_t now_ms, uint32_t ttl_ms)
{
    if (t == NULL || !t->selecting) {
        return false;
    }
    if (t->select_ms == 0U) {
        /* 还没开始计时（结果刚到、一次 poll 都没跑）：现在起算，不算超时 */
        t->select_ms = now_ms;
        return false;
    }
    /* 无符号减：uptime 回绕（约 49 天）时差值仍然正确 */
    if ((uint32_t)(now_ms - t->select_ms) < ttl_ms) {
        return false;
    }
    t->selecting = false;
    t->select_ms = 0;
    return true;
}
