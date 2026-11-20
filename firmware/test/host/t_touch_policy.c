/**
 * t_touch_policy.c — 触摸判据的 host 断言
 *
 * 钉的是「点第几张」「往哪翻」这两件事。真机上它们的错误现象是
 * 「点了没反应」「翻页失灵」「点第二页第一格出来第六张」—— 全都是体感问题，
 * 没法从日志反推，只能在这里穷举坐标。
 */
#include "touch_policy.h"

#include <string.h>

#include "t.h"

/* 800×480、9 张：两页（5+4），条高 96，条从 y=384 起 */
static cand_strip_t strip_of(uint8_t count, uint8_t page)
{
    return cand_strip_layout(count, page, CAND_PANEL_W, CAND_PANEL_H);
}

int main(void)
{
    t_begin("touch_policy");

    const cand_strip_t s9p0 = strip_of(9, 0);
    const cand_strip_t s9p1 = strip_of(9, 1);

    /* ================= 1. 条的基本几何（作为后续断言的前提） ================= */
    {
        t_true(s9p0.visible, "9 张有第 1 页");
        t_eq_int(s9p0.pages, 2, "9 张 2 页");
        t_eq_int(s9p0.per_page, 5, "第 1 页满 5 格");
        t_eq_int(s9p1.first, 5, "第 2 页从第 5 张开始");
        t_eq_int(s9p1.per_page, 4, "第 2 页 4 格（左对齐）");
        t_eq_int(s9p0.strip_y, 384, "条带顶边 = 480 - 96");
        t_eq_int(s9p0.cell_w, 160, "格宽 800/5");
        t_eq_int(s9p0.cell_h, 96, "格高 5:3");
    }

    /* ================= 2. 点选：返回总下标 ================= */
    {
        /* 第 1 页每格的格心 */
        t_eq_int(touch_policy_tap(&s9p0, 80, 432).index, 0, "第 1 格 → 0");
        t_eq_int(touch_policy_tap(&s9p0, 240, 432).index, 1, "第 2 格 → 1");
        t_eq_int(touch_policy_tap(&s9p0, 720, 432).index, 4, "第 5 格 → 4");

        /* 第 2 页第 1 格必须是 5，不是 0：这是「页内下标 vs 总下标」的经典错 */
        const touch_action_t a = touch_policy_tap(&s9p1, 80, 432);
        t_eq_int(a.act, TOUCH_ACT_SELECT, "第 2 页格子可点");
        t_eq_int(a.index, 5, "第 2 页第 1 格 → 总下标 5（不是 0）");
        t_eq_int(touch_policy_tap(&s9p1, 560, 432).index, 8, "第 2 页第 4 格 → 8");
    }

    /* ================= 3. 点选：不该响的地方一律 NONE ================= */
    {
        t_eq_int(touch_policy_tap(&s9p0, 400, 200).act, TOUCH_ACT_NONE, "照片区点击不动");
        t_eq_int(touch_policy_tap(&s9p0, -5, 432).act, TOUCH_ACT_NONE, "左边界外");
        t_eq_int(touch_policy_tap(&s9p0, 400, 383).act, TOUCH_ACT_NONE, "条带上沿之上 1px");
        t_eq_int(touch_policy_tap(&s9p0, 400, 479).act, TOUCH_ACT_SELECT, "条带最下一行仍有效");

        /* 最后一页只有 4 格：右侧 160px 空白不能顺延出第 5 张 */
        t_eq_int(touch_policy_tap(&s9p1, 720, 432).act, TOUCH_ACT_NONE,
                 "末页右侧空白不算命中（否则会点出第 9 张）");

        /* 单张/空：没有条就什么都点不到 */
        const cand_strip_t one = strip_of(1, 0);
        const cand_strip_t zero = strip_of(0, 0);
        t_eq_int(touch_policy_tap(&one, 80, 432).act, TOUCH_ACT_NONE, "单张不画条，点了也没有候选");
        t_eq_int(touch_policy_tap(&zero, 80, 432).act, TOUCH_ACT_NONE, "无候选不响应");
        t_eq_int(touch_policy_tap(NULL, 80, 432).act, TOUCH_ACT_NONE, "NULL 条不崩");
    }

    /* ================= 4. 滑动翻页 ================= */
    {
        const touch_action_t l = touch_policy_swipe(&s9p0, 600, 200, 300, 210);
        t_eq_int(l.act, TOUCH_ACT_PAGE_NEXT, "左滑 → 下一页");

        const touch_action_t r = touch_policy_swipe(&s9p1, 300, 200, 600, 210);
        t_eq_int(r.act, TOUCH_ACT_PAGE_PREV, "右滑 → 上一页");

        /* 阈值：48px 才算 */
        t_eq_int(touch_policy_swipe(&s9p0, 600, 200, 560, 200).act, TOUCH_ACT_NONE,
                 "位移 40px 不足阈值");
        t_eq_int(touch_policy_swipe(&s9p0, 600, 200, 552, 200).act, TOUCH_ACT_PAGE_NEXT,
                 "位移 48px 正好达阈值");
    }

    /* ================= 5. 滑动：不该翻的情形 ================= */
    {
        /* 偏竖直：dx=60 dy=100，2*ady > adx */
        t_eq_int(touch_policy_swipe(&s9p0, 400, 100, 460, 200).act, TOUCH_ACT_NONE,
                 "偏竖直不翻页");
        /* 45° 边界：dx=100 dy=50 → 2*50 == 100，不算超过，仍翻 */
        t_eq_int(touch_policy_swipe(&s9p0, 400, 100, 300, 150).act, TOUCH_ACT_PAGE_NEXT,
                 "45° 以内仍算水平滑动");

        /* 起点落在候选条上：那是点选区，误触不该把条子翻走 */
        t_eq_int(touch_policy_swipe(&s9p0, 700, 430, 200, 430).act, TOUCH_ACT_NONE,
                 "从候选条上起手的横滑不翻页");

        /* 只有一页：发了动作也翻不动，等于让用户以为卡住 */
        const cand_strip_t s5 = strip_of(5, 0);
        t_eq_int(touch_policy_swipe(&s5, 600, 200, 300, 200).act, TOUCH_ACT_NONE,
                 "只有一页不产生翻页动作");

        const cand_strip_t one = strip_of(1, 0);
        t_eq_int(touch_policy_swipe(&one, 600, 200, 300, 200).act, TOUCH_ACT_NONE,
                 "无条时不翻页");
        t_eq_int(touch_policy_swipe(NULL, 600, 200, 300, 200).act, TOUCH_ACT_NONE,
                 "NULL 条不崩");
    }

    /* ================= 6. 翻页后的点击仍然落在正确的总下标 ================= */
    {
        /* 模拟：第 1 页左滑到第 2 页，然后点第 3 格 */
        cand_strip_t cur = s9p0;
        const touch_action_t sw = touch_policy_swipe(&cur, 600, 200, 300, 200);
        t_eq_int(sw.act, TOUCH_ACT_PAGE_NEXT, "翻到下一页");

        cur = strip_of(9, 1);
        t_eq_int(touch_policy_tap(&cur, 400, 432).index, 7, "第 2 页第 3 格 → 总下标 7");
    }

    /* ================= 7. 麦克风角标的命中（与 display 同一份几何） =================
     *
     * 角标是**唯一常驻、与场景无关**的触摸目标。判错的表现有两种，都不会报错：
     *   - 命中区偏了 → 用户点角标没反应（他会以为触屏坏了）；
     *   - 命中区太大 → 点候选条最右一格却把麦静音了（他会以为点选失灵）。
     * 所以既要断言"角标内一定命中"，也要断言"候选条上一定不命中"。
     */
    {
        /* 800×480 时角标 = (724,12,64,64)，中心 (756,44) */
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 756, 44), "角标中心命中");
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 724, 12), "角标左上角命中（闭）");
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 787, 75), "角标右下内侧命中");

        t_true(!touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 788, 44), "右边界外（开）不命中");
        t_true(!touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 756, 76), "下边界外不命中");
        t_true(!touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 700, 44), "角标左侧不命中");
        t_true(!touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, -1, -1), "(-1,-1) 不命中");

        /* 与候选条不抢同一次触摸：候选条在底部 96px，角标在顶部 */
        const cand_strip_t s9 = strip_of(9, 0);
        bool any_cell_hit_badge = false;
        for (int i = 0; i < s9.per_page; i++) {
            const cand_rect_t c = s9.cell[i];
            if (c.w <= 0 || c.h <= 0) {
                continue;
            }
            const int16_t cx = (int16_t)(c.x + c.w / 2);
            const int16_t cy = (int16_t)(c.y + c.h / 2);
            if (touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, cx, cy)) {
                any_cell_hit_badge = true;
            }
        }
        t_true(!any_cell_hit_badge, "任何候选格中心都不落在角标上");

        /* 配对页上角标同样可点（未绑定设备默认静音，那里是唯一的开麦入口）。
         * 判据本身与场景无关 —— "能不能点"由 app_touch 的顺序保证，
         * 这里断言的是"坐标算得对"，不重复测场景分支 */
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 756, 44), "配对页同一坐标也命中");

        /* 极端小屏：装不下就不可点，且不返回负坐标导致的假命中 */
        t_true(!touch_policy_mic_badge(40, 40, 0, 0), "小屏角标不可点");
        t_true(!touch_policy_mic_badge(0, 0, 756, 44), "0×0 屏不命中");
    }

    return t_summary();
}
