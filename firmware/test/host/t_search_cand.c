/**
 * t_search_cand.c — 候选列表契约 + 候选条几何的纯逻辑断言
 *
 * 两块都是「错了只能靠肉眼在真机上发现」的东西：
 *   1. 解析器吃云端字节（不可信输入），越界/错位必须当场拒绝而不是画出错列表；
 *   2. 候选条几何由 display 画、由 touch 命中，算两遍就会错位。
 */
#include "app_search.h"
#include "cand_layout.h"

#include "t.h"

#define SCREEN_W 800
#define SCREEN_H 480

/* ---------------------------------------------------------------- 造载荷 */

/** 把 count 个 id 写进 buf，返回总字节数。id 由序号生成，保证互不相同 */
static size_t make_payload(uint8_t *buf, size_t cap, uint8_t count)
{
    if (cap < APP_SEARCH_BYTES(count)) {
        return 0;
    }
    buf[0] = count;
    for (uint8_t i = 0; i < count; i++) {
        char id[APP_SEARCH_ID_MAX];
        /* 形如 0000000i-0000-4000-8000-00000000000i */
        snprintf(id, sizeof(id), "%08x-0000-4000-8000-%012x", i + 1U, i + 1U);
        memcpy(buf + 1U + (size_t)i * APP_SEARCH_ID_LEN, id, APP_SEARCH_ID_LEN);
    }
    return APP_SEARCH_BYTES(count);
}

static const char *ID0 = "7f3a1c2e-1111-4000-8000-000000000001";

static void put_id(uint8_t *buf, uint8_t i, const char *id)
{
    memcpy(buf + 1U + (size_t)i * APP_SEARCH_ID_LEN, id, APP_SEARCH_ID_LEN);
}

int main(void)
{
    t_begin("search_cand");

    uint8_t buf[512];
    app_search_result_t res;

    /* ================= 1. id 校验 ================= */
    {
        t_true(app_search_id_valid(ID0), "合法 uuid");
        t_true(app_search_id_valid("ABCDEF01-2222-4000-8000-00000000000F"), "大写 hex 也合法");
        t_true(!app_search_id_valid(NULL), "NULL 不合法");
        t_true(!app_search_id_valid("00000000-0000-0000-0000-000000000000"), "全 0 是占位不是资产");
        t_true(!app_search_id_valid("7f3a1c2e-1111-4000-8000-00000000000z"), "非 hex 字符拒绝");
        t_true(!app_search_id_valid("7f3a1c2e 1111 4000 8000 000000000001"), "空格拒绝（不是分隔符）");
        t_true(!app_search_id_valid("../../etc/passwd-0000-0000-00000000"), "路径字符拒绝");
    }

    /* ================= 2. 解析：正常路径 ================= */
    {
        memset(buf, 0, sizeof(buf));
        size_t n = make_payload(buf, sizeof(buf), 3);
        t_eq_int(app_search_parse(buf, n, &res), APP_OK, "3 张解析成功");
        t_eq_int(res.count, 3, "count=3");
        char want[APP_SEARCH_ID_MAX];
        snprintf(want, sizeof(want), "%08x-0000-4000-8000-%012x", 2U, 2U);
        t_eq_str(res.asset_id[1], want, "第 2 项内容正确");
        t_eq_int(res.asset_id[2][APP_SEARCH_ID_LEN], '\0', "id 以 NUL 结尾");

        n = make_payload(buf, sizeof(buf), APP_SEARCH_MAX);
        t_eq_int(app_search_parse(buf, n, &res), APP_OK, "9 张（上限）解析成功");
        t_eq_int(res.count, APP_SEARCH_MAX, "count=9");

        buf[0] = 0;
        t_eq_int(app_search_parse(buf, 1, &res), APP_OK, "0 张也是合法载荷");
        t_eq_int(res.count, 0, "0 张 count=0");
    }

    /* ================= 3. 解析：拒绝路径 ================= */
    {
        memset(buf, 0, sizeof(buf));
        t_eq_int(app_search_parse(NULL, 10, &res), APP_ERR_INVALID_ARG, "buf 为 NULL 拒绝");
        t_eq_int(app_search_parse(buf, 10, NULL), APP_ERR_INVALID_ARG, "out 为 NULL 拒绝");
        t_eq_int(app_search_parse(buf, 0, &res), APP_ERR_INVALID_ARG, "len=0 拒绝");

        size_t n = make_payload(buf, sizeof(buf), 9);
        buf[0] = APP_SEARCH_MAX + 1;
        t_eq_int(app_search_parse(buf, n, &res), APP_ERR_INVALID_ARG, "count 超上限拒绝");
        t_eq_int(res.count, 0, "拒绝后 count 归零（不留半成品）");

        buf[0] = 9;
        t_eq_int(app_search_parse(buf, n - 1, &res), APP_ERR_INVALID_ARG, "载荷被截断拒绝");
        t_eq_int(app_search_parse(buf, 1, &res), APP_ERR_INVALID_ARG, "只有 count 没有内容拒绝");

        /* 多给的字节不拒绝：将来尾部追加字段时老固件不该立刻失效 */
        t_eq_int(app_search_parse(buf, sizeof(buf), &res), APP_OK, "尾部多余字节接受");
        t_eq_int(res.count, 9, "多余字节不影响 count");

        make_payload(buf, sizeof(buf), 3);
        put_id(buf, 1, "00000000-0000-0000-0000-000000000000");
        t_eq_int(app_search_parse(buf, APP_SEARCH_BYTES(3), &res), APP_ERR_INVALID_ARG,
                 "含全 0 占位 id 整条拒绝");

        make_payload(buf, sizeof(buf), 3);
        put_id(buf, 2, "7f3a1c2e_1111_4000_8000_000000000001");
        t_eq_int(app_search_parse(buf, APP_SEARCH_BYTES(3), &res), APP_ERR_INVALID_ARG,
                 "含非法字符整条拒绝");

        /* 重复：两次检索出现在同一列表里，点第 1 张还是第 2 张就说不清了 */
        make_payload(buf, sizeof(buf), 3);
        /* 把第 2 项改成与第 1 项同值（造出来的第 1 项是 ...0001） */
        put_id(buf, 1, "00000001-0000-4000-8000-000000000001");
        t_eq_int(app_search_parse(buf, APP_SEARCH_BYTES(3), &res), APP_ERR_INVALID_ARG,
                 "重复 id 整条拒绝");

        /* 拒绝时输出必须清干净：否则渲染层会读到上一次的 id */
        make_payload(buf, sizeof(buf), 3);
        put_id(buf, 0, "zzzzzzzz-0000-4000-8000-000000000001");
        app_search_parse(buf, APP_SEARCH_BYTES(3), &res);
        t_eq_int(res.count, 0, "拒绝后 count=0");
        t_eq_int(res.asset_id[0][0], 0, "拒绝后首个 id 清空");
    }

    /* ================= 4. 解析：不越界（ASan 兜底，这里断语义） ================= */
    {
        const uint8_t one[] = {
            1,
            'a', 'b', 'c', 'd', 'e', 'f', '0', '1', '-', '2', '3', '4', '5', '-',
            '4', '0', '0', '0', '-', '8', '0', '0', '0', '-', '0', '0', '0', '0',
            '0', '0', '0', '0', '0', '0', '0', '1'
        };
        t_eq_int(sizeof(one), APP_SEARCH_BYTES(1), "定长算式与实际长度一致");
        t_eq_int(app_search_parse(one, sizeof(one), &res), APP_OK, "刚好够长的载荷解析成功");
        t_eq_str(res.asset_id[0], "abcdef01-2345-4000-8000-000000000001", "内容逐字节对齐");
    }

    /* ================= 5. 页数算术 ================= */
    {
        t_eq_int(cand_page_count(0), 0, "0 张无条");
        t_eq_int(cand_page_count(1), 0, "1 张不画条（直接全屏）");
        t_eq_int(cand_page_count(2), 1, "2 张 1 页");
        t_eq_int(cand_page_count(5), 1, "5 张正好 1 页");
        t_eq_int(cand_page_count(6), 2, "6 张 2 页");
        t_eq_int(cand_page_count(9), 2, "9 张 2 页");
        t_eq_int(cand_page_count(APP_SEARCH_MAX), 2, "上限 9 张仍是 2 页");

        t_eq_int(cand_page_of_index(0), 0, "第 0 张在第 1 页");
        t_eq_int(cand_page_of_index(4), 0, "第 4 张在第 1 页");
        t_eq_int(cand_page_of_index(5), 1, "第 5 张在第 2 页");
        t_eq_int(cand_page_of_index(8), 1, "第 8 张在第 2 页");
    }

    /* ================= 6. 布局 ================= */
    {
        cand_strip_t s = cand_strip_layout(1, 0, SCREEN_W, SCREEN_H);
        t_true(!s.visible, "单张不画条");
        t_eq_int(s.pages, 0, "单张 pages=0");
        t_eq_int(s.per_page, 0, "单张 per_page=0");

        s = cand_strip_layout(0, 0, SCREEN_W, SCREEN_H);
        t_true(!s.visible, "0 张不画条");

        s = cand_strip_layout(5, 0, SCREEN_W, SCREEN_H);
        t_true(s.visible, "5 张画条");
        t_eq_int(s.pages, 1, "1 页");
        t_eq_int(s.per_page, 5, "本页 5 格");
        t_eq_int(s.cell_w, 160, "格宽 160（800/5 整除）");
        t_eq_int(s.cell_h, 96, "格高 96（5:3）");
        t_eq_int(s.strip_y, 480 - 96, "条带贴底");
        t_eq_int(s.cell[4].x, 640, "第 5 格起始 x=640");
        t_eq_int(s.cell[4].x + s.cell[4].w, SCREEN_W, "第 5 格右边界贴屏右（无留白）");
        t_eq_int(s.cell[0].y, s.strip_y, "格顶与条带顶对齐");

        /* 相邻格严丝合缝：重叠会让两个格子的命中区间交叠，缝隙会让点击掉空 */
        int contig = 1;
        for (uint8_t i = 0; i + 1U < s.per_page; i++) {
            if (s.cell[i].x + s.cell[i].w != s.cell[i + 1].x) {
                contig = 0;
            }
        }
        t_true(contig, "相邻格无缝隙无重叠");

        s = cand_strip_layout(9, 0, SCREEN_W, SCREEN_H);
        t_eq_int(s.page, 0, "9 张第 1 页");
        t_eq_int(s.first, 0, "第 1 页首张 0");
        t_eq_int(s.per_page, 5, "第 1 页 5 格");

        s = cand_strip_layout(9, 1, SCREEN_W, SCREEN_H);
        t_eq_int(s.page, 1, "第 2 页");
        t_eq_int(s.first, 5, "第 2 页首张下标 5");
        t_eq_int(s.per_page, 4, "第 2 页 4 格");
        /* 4 张不足 5 格 → 整组居中：(800-4*160)/2 = 80，第 4 格 80+3*160 = 560 */
        t_eq_int(s.cell[0].x, 80, "4 格时起点居中 x=80");
        t_eq_int(s.cell[3].x, 560, "第 4 格起始 x=560");
        t_eq_int(s.cell[4].w, 0, "不存在的第 5 格宽为 0");

        /* 3 张：真机照片上左对齐时右侧空出 320px，读成「三块图贴在左下角」。
         * 现在整组居中 (800-480)/2 = 160，且左右留白相等。 */
        s = cand_strip_layout(3, 0, SCREEN_W, SCREEN_H);
        t_eq_int(s.cell[0].x, 160, "3 格时起点居中 x=160");
        t_eq_int(s.cell[0].x, SCREEN_W - (s.cell[2].x + s.cell[2].w), "3 格左右留白相等");
        t_eq_int(s.cell[1].x, s.cell[0].x + s.cell[0].w, "居中后相邻格仍无缝隙");

        /* 2 张：(800-320)/2 = 240 */
        s = cand_strip_layout(2, 0, SCREEN_W, SCREEN_H);
        t_eq_int(s.cell[0].x, 240, "2 格时起点居中 x=240");

        /* 越界页码 clamp，不崩 */
        s = cand_strip_layout(9, 7, SCREEN_W, SCREEN_H);
        t_eq_int(s.page, 1, "越界页码落到最后一页");
        s = cand_strip_layout(5, 3, SCREEN_W, SCREEN_H);
        t_eq_int(s.page, 0, "单页时越界页码落到第 1 页");
    }

    /* ================= 7. 命中 ================= */
    {
        cand_strip_t s = cand_strip_layout(5, 0, SCREEN_W, SCREEN_H);
        t_eq_int(cand_strip_hit(&s, 80, 430), 0, "第 1 格中心 → 0");
        t_eq_int(cand_strip_hit(&s, 160, 430), 1, "分界线上算右边那格 → 1");
        t_eq_int(cand_strip_hit(&s, 159, 430), 0, "分界线左边 1px → 0");
        t_eq_int(cand_strip_hit(&s, 799, 479), 4, "右下角 → 4");
        t_eq_int(cand_strip_hit(&s, 800, 430), -1, "屏幕外 → 未命中");
        t_eq_int(cand_strip_hit(&s, 80, 384), 0, "条带上边界含");
        t_eq_int(cand_strip_hit(&s, 80, 383), -1, "条带上 1px 属于照片区");
        t_eq_int(cand_strip_hit(&s, 80, 480), -1, "屏幕下边界外");
        t_eq_int(cand_strip_hit(&s, -1, 430), -1, "负坐标");
        t_eq_int(cand_strip_hit(NULL, 80, 430), -1, "NULL 不崩");

        /* 第二页返回总下标，不是页内下标 —— 这是最容易写错的一处 */
        s = cand_strip_layout(9, 1, SCREEN_W, SCREEN_H);
        t_eq_int(cand_strip_hit(&s, 80, 430), 5, "第 2 页首格 → 总下标 5");
        t_eq_int(cand_strip_hit(&s, 639, 430), 8, "第 2 页末格 → 总下标 8");
        /* 4 格居中后占 80..720，720..800 才是空白 */
        t_eq_int(cand_strip_hit(&s, 750, 430), -1, "第 2 页第 5 格不存在，右侧空白判未命中");

        /* 3 张：整组居中 x0=160。命中必须跟着布局走。
         *
         * 这条钉的是一个真实发生过的 bug：命中曾经用 `idx = x / cell_w`，
         * 在从 x=0 起排的旧布局下碰巧正确；改成居中之后，点第 3 格
         * (480..639) 算出来 480/160 = 3 >= per_page，直接判未命中。
         * 屏上条子画着，用户点右边几格却毫无反应。上面那些 5 张 / 9 张的断言
         * 全部照样通过（5 张 x0=0、9 张第 2 页 x0=80 恰好等于半格），
         * 所以必须专设一组「非整除偏移」的坐标。 */
        s = cand_strip_layout(3, 0, SCREEN_W, SCREEN_H);
        t_eq_int(cand_strip_hit(&s, 160, 430), 0, "3 张居中：首格左边界 → 0");
        t_eq_int(cand_strip_hit(&s, 200, 430), 0, "3 张居中：首格格心 → 0");
        t_eq_int(cand_strip_hit(&s, 520, 430), 2, "3 张居中：末格格心 → 2（旧算法在此判未命中）");
        t_eq_int(cand_strip_hit(&s, 639, 430), 2, "3 张居中：末格右边界内 → 2");
        t_eq_int(cand_strip_hit(&s, 640, 430), -1, "3 张居中：末格右侧空白 → 未命中");
        t_eq_int(cand_strip_hit(&s, 159, 430), -1, "3 张居中：首格左侧空白 → 未命中");

        s = cand_strip_layout(1, 0, SCREEN_W, SCREEN_H);
        t_eq_int(cand_strip_hit(&s, 80, 430), -1, "无条时任何点击都不选中");
    }

    /* ================= 8. 翻页 ================= */
    {
        cand_strip_t s = cand_strip_layout(9, 0, SCREEN_W, SCREEN_H);
        t_eq_int(cand_strip_page_next(&s), 1, "第 1 页 → 第 2 页");
        s.page = 1;
        t_eq_int(cand_strip_page_next(&s), 1, "最后一页再翻停住（不循环）");
        t_eq_int(cand_strip_page_prev(&s), 0, "第 2 页 → 第 1 页");
        s.page = 0;
        t_eq_int(cand_strip_page_prev(&s), 0, "第 1 页再翻停住");

        s = cand_strip_layout(5, 0, SCREEN_W, SCREEN_H);
        t_eq_int(cand_strip_page_next(&s), 0, "单页左滑不动");
        t_eq_int(cand_strip_page_prev(&s), 0, "单页右滑不动");

        s = cand_strip_layout(1, 0, SCREEN_W, SCREEN_H);
        t_eq_int(cand_strip_page_next(&s), 0, "无条时翻页返回 0");
        t_eq_int(cand_strip_page_next(NULL), 0, "NULL 翻页不崩");
    }

    /* ================= 9. 载荷尾部 flags（v1.1 追加，双向兼容） =================
     *
     * 这一节钉的是「新固件读老载荷」与「老固件读新载荷」两个方向都成立：
     *   - 老载荷没有 flags 字节 → count 之后的槽不许被读成脏值，flags 必须为 0；
     *   - 新载荷多 1 字节 → 解析器接受，且 ui_model 能只读那 1 字节拿到降级位。
     * 两个方向任一做反，表现都是「角标常亮」或「角标永不亮」，而没有任何报错。
     */
    {
        uint8_t buf[APP_SEARCH_FLAGS_OFF(APP_SEARCH_MAX) + 1U];
        app_search_result_t r;

        t_eq_int(APP_SEARCH_FLAGS_OFF(0), 1, "flags 下标（count=0）= 1");
        t_eq_int(APP_SEARCH_FLAGS_OFF(2), 1 + 2 * APP_SEARCH_ID_LEN, "flags 下标（count=2）");

        memset(buf, 0, sizeof(buf));
        size_t n = make_payload(buf, sizeof(buf), 2);
        t_eq_int((long)n, (long)APP_SEARCH_BYTES(2), "make_payload 写出的长度 = 最小长度");

        /* ---- 老载荷（正好最小长度）---- */
        t_eq_int(app_search_parse(buf, n, &r), APP_OK, "老载荷（无尾部 flags）仍能解析");
        t_eq_int(r.count, 2, "老载荷 count=2");
        t_eq_int(r.flags, 0, "老载荷 flags 默认 0（不降级）");
        t_true(!app_search_is_degraded(buf, n), "老载荷 is_degraded=false");

        /* ---- 新载荷：多 1 字节 flags ---- */
        buf[APP_SEARCH_FLAGS_OFF(2)] = APP_SEARCH_FLAG_DEGRADED;
        t_eq_int(app_search_parse(buf, APP_SEARCH_FLAGS_OFF(2) + 1U, &r), APP_OK,
                 "带 flags 的载荷能解析");
        t_eq_int(r.count, 2, "带 flags 时 count 不变（flags 不许被当成 count）");
        t_true((r.flags & APP_SEARCH_FLAG_DEGRADED) != 0, "flags 位读出");
        t_true(app_search_is_degraded(buf, APP_SEARCH_FLAGS_OFF(2) + 1U), "is_degraded=true");
        t_true(app_search_is_degraded(buf, APP_SEARCH_FLAGS_OFF(2) + 1U),
               "is_degraded 与 parse 的 flags 一致（同一条真相）");

        /* ---- 未知位（将来追加）：解析接受，且不算降级 ---- */
        buf[APP_SEARCH_FLAGS_OFF(2)] = 0x80;
        t_eq_int(app_search_parse(buf, APP_SEARCH_FLAGS_OFF(2) + 1U, &r), APP_OK,
                 "未知 flags 位不报错（前向兼容）");
        t_true(!app_search_is_degraded(buf, APP_SEARCH_FLAGS_OFF(2) + 1U), "未知位不算降级");

        /* ---- 读不出 = 不降级（唯一安全的默认值）---- */
        memset(buf, 0, sizeof(buf));
        n = make_payload(buf, sizeof(buf), 3);
        t_true(!app_search_is_degraded(NULL, 10), "NULL → false");
        t_true(!app_search_is_degraded(buf, 0), "len=0 → false");
        t_true(!app_search_is_degraded(buf, n), "没有尾部字节 → false");
        const uint8_t saved = buf[0];
        buf[0] = (uint8_t)(APP_SEARCH_MAX + 1);
        t_true(!app_search_is_degraded(buf, sizeof(buf)), "count 越界 → false");
        buf[0] = saved;
        t_true(!app_search_is_degraded(buf, 1), "只有 count 字节 → false");

        /* ---- flags 位置在最后一个 id 之后，不许覆盖任何 id ---- */
        memset(buf, 0, sizeof(buf));
        n = make_payload(buf, sizeof(buf), 9);
        buf[APP_SEARCH_FLAGS_OFF(9)] = APP_SEARCH_FLAG_DEGRADED;
        t_eq_int(app_search_parse(buf, APP_SEARCH_FLAGS_OFF(9) + 1U, &r), APP_OK,
                 "9 张 + flags 能解析");
        t_eq_int(r.count, 9, "9 张 count 正确");
        t_true(app_search_id_valid(r.asset_id[8]), "第 9 张 id 未被 flags 破坏（位置正确）");

        /* 9 张时 flags 下标 = 1 + 324 = 325，缓冲 326 字节刚好 */
        t_eq_int(APP_SEARCH_FLAGS_OFF(9) + 1, 326, "9 张载荷总长 = 326（含 flags）");
    }

    return t_summary();
}
