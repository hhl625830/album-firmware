/**
 * t_cand_table.c — 候选表与页码的 host 断言
 *
 * 断的是"点了第几张"这类算术。这些错了的现象是：翻页翻不动、点第 3 张出来第 4 张、
 * 或者候选被截短后翻页直接消失 —— 三种都极难从日志反推，只能靠这里钉住。
 */
#include "cand_table.h"

#include <string.h>

#include "t.h"

static void mk_res(app_search_result_t *r, uint8_t n)
{
    memset(r, 0, sizeof(*r));
    r->count = n;
    for (uint8_t i = 0; i < n && i < APP_SEARCH_MAX; i++) {
        /* 第 i 张的 id 里带 i，取错下标立刻看得出来 */
        snprintf(r->asset_id[i], APP_SEARCH_ID_MAX,
                 "0000000%d-0000-4000-8000-00000000000%d", (int)(i % 10), (int)(i % 10));
    }
}

int main(void)
{
    t_begin("cand_table");

    /* ================= 1. 页数算式 ================= */
    {
        t_eq_int(app_cand_pages_of(0), 0, "0 张没有页（不画条）");
        t_eq_int(app_cand_pages_of(1), 0, "1 张没有页：直接铺满");
        t_eq_int(app_cand_pages_of(2), 1, "2 张 1 页");
        t_eq_int(app_cand_pages_of(5), 1, "正好一页");
        t_eq_int(app_cand_pages_of(6), 2, "6 张 2 页（5+1）");
        t_eq_int(app_cand_pages_of(9), 2, "产品上限 9 张 = 5+4");
        t_eq_int(app_cand_pages_of(10), 2, "上限外也不越界");

        t_eq_int(app_cand_page_of_index(0), 0, "第 0 张在第 1 页");
        t_eq_int(app_cand_page_of_index(4), 0, "第 4 张仍在第 1 页");
        t_eq_int(app_cand_page_of_index(5), 1, "第 5 张跨到第 2 页");
        t_eq_int(app_cand_page_of_index(8), 1, "第 8 张在第 2 页");
    }

    /* ================= 2. 复位与写入 ================= */
    {
        cand_table_t t;
        cand_table_reset(&t);
        t_eq_int(cand_table_count(&t), 0, "reset 后无候选");
        t_eq_int(cand_table_pages(&t), 0, "reset 后无页");
        t_eq_int(cand_table_page(&t), 0, "reset 后页码 0");

        app_search_result_t r;
        mk_res(&r, 9);
        cand_table_set(&t, &r);
        t_eq_int(cand_table_count(&t), 9, "写入后 9 张");
        t_eq_int(cand_table_pages(&t), 2, "9 张 2 页");
        t_eq_int(cand_table_page(&t), 0, "新结果从第 0 页开始");
    }

    /* ================= 3. 翻页边界 ================= */
    {
        cand_table_t t;
        app_search_result_t r;
        mk_res(&r, 9);
        cand_table_set(&t, &r);

        cand_table_next(&t);
        t_eq_int(cand_table_page(&t), 1, "翻到第 2 页");
        cand_table_next(&t);
        t_eq_int(cand_table_page(&t), 1, "最后一页再翻停住，不循环");

        cand_table_prev(&t);
        t_eq_int(cand_table_page(&t), 0, "翻回第 1 页");
        cand_table_prev(&t);
        t_eq_int(cand_table_page(&t), 0, "第一页再翻停住");

        cand_table_goto(&t, 99);
        t_eq_int(cand_table_page(&t), 1, "goto 越界 clamp 到最后一页");
        cand_table_goto(&t, 0);
        t_eq_int(cand_table_page(&t), 0, "goto 第 0 页");
    }

    /* ================= 4. 无条时页码恒 0 ================= */
    {
        cand_table_t t;
        cand_table_reset(&t);
        cand_table_goto(&t, 3);
        t_eq_int(cand_table_page(&t), 0, "没有候选时 goto 不产生页码");
        cand_table_next(&t);
        t_eq_int(cand_table_page(&t), 0, "没有候选时 next 不动");
        cand_table_prev(&t);
        t_eq_int(cand_table_page(&t), 0, "没有候选时 prev 不动");

        app_search_result_t one;
        mk_res(&one, 1);
        cand_table_set(&t, &one);
        cand_table_next(&t);
        t_eq_int(cand_table_page(&t), 0, "单张没有第 2 页");
        t_eq_int(cand_table_pages(&t), 0, "单张 pages 为 0");
    }

    /* ================= 5. 新一轮结果必须甩掉旧页码 ================= */
    {
        cand_table_t t;
        app_search_result_t r;
        mk_res(&r, 9);
        cand_table_set(&t, &r);
        cand_table_next(&t);
        t_eq_int(cand_table_page(&t), 1, "先停在第 2 页");

        app_search_result_t r2;
        mk_res(&r2, 3);
        cand_table_set(&t, &r2);
        t_eq_int(cand_table_page(&t), 0, "新结果复位到第 0 页（否则条子从中间开始）");
        t_eq_int(cand_table_pages(&t), 1, "3 张只有 1 页");
    }

    /* ================= 6. 取某张 ================= */
    {
        cand_table_t t;
        app_search_result_t r;
        mk_res(&r, 9);
        cand_table_set(&t, &r);

        char buf[APP_SEARCH_ID_MAX];
        t_true(cand_table_at(&t, 0, buf, sizeof(buf)), "取第 0 张成功");
        t_true(strcmp(buf, r.asset_id[0]) == 0, "第 0 张 id 正确");

        t_true(cand_table_at(&t, 7, buf, sizeof(buf)), "取第 7 张成功");
        t_true(strcmp(buf, r.asset_id[7]) == 0, "第 7 张 id 正确（不是页内下标）");

        t_true(!cand_table_at(&t, 9, buf, sizeof(buf)), "越界（count=9）失败");
        t_eq_int(buf[0], '\0', "越界时 buf 被置空，调用方拿到的一定是可用字符串");

        t_true(!cand_table_at(&t, 200, buf, sizeof(buf)), "越界（200）失败不崩");
    }

    /* ================= 7. 缓冲太小：截断不越界 ================= */
    {
        cand_table_t t;
        app_search_result_t r;
        mk_res(&r, 1);
        cand_table_set(&t, &r);

        char tiny[8];
        memset(tiny, 'X', sizeof(tiny));
        t_true(cand_table_at(&t, 0, tiny, sizeof(tiny)), "小缓冲也返回成功（可用的前缀）");
        t_eq_int((int)strlen(tiny), (int)(sizeof(tiny) - 1), "按 cap 截断到 7 字符");
        t_eq_int(tiny[sizeof(tiny) - 1], '\0', "末尾 NUL 不越界");

        char one[1];
        t_true(cand_table_at(&t, 0, one, sizeof(one)), "cap=1 仍可调用");
        t_eq_int(one[0], '\0', "cap=1 时只能放 NUL");
    }

    /* ================= 8. 空指针一律不崩 ================= */
    {
        cand_table_reset(NULL);
        cand_table_set(NULL, NULL);
        cand_table_next(NULL);
        cand_table_prev(NULL);
        cand_table_goto(NULL, 1);
        t_eq_int(cand_table_count(NULL), 0, "NULL 表 count=0");
        t_eq_int(cand_table_pages(NULL), 0, "NULL 表 pages=0");
        t_eq_int(cand_table_page(NULL), 0, "NULL 表 page=0");

        char buf[APP_SEARCH_ID_MAX];
        t_true(!cand_table_at(NULL, 0, buf, sizeof(buf)), "NULL 表取值为 false");

        cand_table_t t;
        cand_table_reset(&t);
        t_true(!cand_table_at(&t, 0, NULL, 16), "NULL 缓冲返回 false");
        t_true(!cand_table_at(&t, 0, buf, 0), "cap=0 返回 false");

        /* set 传 NULL = 清空，不是"保持原样"：调用方用它表达"这轮没有候选" */
        app_search_result_t r;
        mk_res(&r, 5);
        cand_table_set(&t, &r);
        cand_table_set(&t, NULL);
        t_eq_int(cand_table_count(&t), 0, "set(NULL) 等价于清空");
        t_eq_int(cand_table_page(&t), 0, "set(NULL) 后页码归零");
    }

    return t_summary();
}
