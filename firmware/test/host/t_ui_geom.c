/**
 * t_ui_geom.c — 麦克风角标与顶部横条的几何断言
 *
 * 钉的是三件**只在真机上才会暴露、而且看起来像别的问题**的事：
 *
 *   1. 角标与候选条不能有交集。交集的表现是「点第 5 张照片，结果麦克风被静音了」——
 *      用户以为点选失灵，而代码里没有任何一条日志是错的。
 *   2. 角标与横条不能重叠。重叠的表现是横条把角标的右半边遮住，看起来像图标缺了一块。
 *   3. 角标必须落在屏幕内。越界（例如 800-12-64 算成 724 却用了 640 宽的屏）的表现是
 *      「图标只露出一半」，而触摸命中区仍在屏幕外 —— 点得到的地方和看得见的地方不一样。
 *
 * 穷举 count = 2..9（1 张不画条）× page 0..1：条子的格位随张数变化，
 * 只测一个组合等于什么都没测。
 */
#include "ui_geom.h"

#include <stdbool.h>
#include <string.h>

#include "cand_layout.h"
#include "t.h"

/** 两个矩形是否相交（半开区间，与 ui_rect_hit 同一套判据） */
static bool overlap(cand_rect_t a, cand_rect_t b)
{
    return !(a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y || b.y + b.h <= a.y);
}

static void dump(const char *what, cand_rect_t r)
{
    printf("    %s = (%d,%d,%dx%d)\n", what, (int)r.x, (int)r.y, (int)r.w, (int)r.h);
}

int main(void)
{
    t_begin("ui_geom");

    const int16_t W = 800;
    const int16_t H = 480;

    const cand_rect_t badge = ui_mic_badge_rect(W, H);
    const cand_rect_t bar   = ui_hint_bar_rect(W, H);

    /* ================= 1. 基本几何 ================= */
    {
        /* 右上角：x = 800 - 12 - 64 = 724，y = 12 */
        t_eq_int(badge.x, W - UI_EDGE_MARGIN - UI_MIC_BADGE_SIZE, "角标 x 贴右边距");
        t_eq_int(badge.y, UI_EDGE_MARGIN, "角标 y 贴上边距");
        t_eq_int(badge.w, UI_MIC_BADGE_SIZE, "角标宽 = 64");
        t_eq_int(badge.h, UI_MIC_BADGE_SIZE, "角标高 = 64");

        t_eq_int(bar.x, UI_EDGE_MARGIN, "横条 x = 左边距");
        t_eq_int(bar.y, UI_EDGE_MARGIN, "横条 y = 上边距");
        t_eq_int(bar.h, UI_HINT_BAR_H, "横条高 = 32");
        t_eq_int(bar.w, W - (UI_MIC_BADGE_SIZE + 3 * UI_EDGE_MARGIN), "横条宽 = 屏宽 - 角标 - 3 留白");

        if (badge.x != 724 || bar.w != 700 || bar.w <= 0) {
            dump("badge", badge);
            dump("bar", bar);
        }
    }

    /* ================= 2. 横条与角标不重叠，且留出 12px 视觉缝 ================= */
    {
        t_eq_int(bar.x + bar.w, badge.x - UI_EDGE_MARGIN, "横条右边界 = 角标左边界 - 留白");
        t_true(!overlap(bar, badge), "横条与角标无交集");
    }

    /* ================= 3. 角标完全在屏幕内 ================= */
    {
        t_true(badge.x >= 0 && badge.y >= 0, "角标左上不出屏");
        t_true(badge.x + badge.w <= W, "角标右边不出屏");
        t_true(badge.y + badge.h <= H, "角标下边不出屏");
    }

    /* ================= 4. 角标 vs 候选条：count 2..9 × page 0..1 全组合无交集 =====
     *
     * 这是本文件存在的头号理由。候选条占满屏宽、贴底 96px；角标在顶部，
     * 所以理论上天然不相交 —— 但「理论上」正是要穷举一遍的东西：
     * 一旦有人把条高从 96 调大、或把角标挪到右下角（PRD 原文写的是右下角），
     * 这条断言会立刻红，而不是等用户在真机上点到第 5 格才发现。 */
    {
        int checked = 0;
        for (uint8_t count = 2; count <= 9; count++) {
            for (uint8_t page = 0; page <= 1; page++) {
                const cand_strip_t s = cand_strip_layout(count, page, W, H);
                if (!s.visible) {
                    continue; /* 该组合没有条目（例如 2 张只有 1 页，page=1 不存在） */
                }
                checked++;
                for (int i = 0; i < s.per_page; i++) {
                    if (s.cell[i].w <= 0 || s.cell[i].h <= 0) {
                        continue;
                    }
                    if (overlap(badge, s.cell[i])) {
                        char name[64];
                        snprintf(name, sizeof(name), "角标与 count=%u page=%u 第 %d 格相交",
                                 (unsigned)count, (unsigned)page, i);
                        t_true(false, name);
                        dump("badge", badge);
                        dump("cell", s.cell[i]);
                    } else {
                        t_pass++;
                    }
                }
            }
        }
        /* 组合覆盖度自检：漏了组合就等于漏了断言，而这在 PASS 的输出里看不出来 */
        t_true(checked >= 14, "覆盖 ≥14 个 (count,page) 有效组合");
        printf("    穷举组合数 = %d\n", checked);
    }

    /* ================= 5. 命中判据 ================= */
    {
        t_true(ui_rect_hit(&badge, 756, 44), "角标中心可点");
        t_true(ui_rect_hit(&badge, badge.x, badge.y), "左上角（闭）可点");
        t_true(!ui_rect_hit(&badge, badge.x + badge.w, badge.y), "右边界（开）不可点");
        t_true(!ui_rect_hit(&badge, badge.x, badge.y + badge.h), "下边界（开）不可点");
        t_true(!ui_rect_hit(&badge, badge.x - 1, badge.y), "左外侧不可点");
        t_true(!ui_rect_hit(&badge, 0, 0), "屏幕左上不可点");
        /* 触摸驱动用 (-1,-1) 表示"无触摸"：绝不能命中 */
        t_true(!ui_rect_hit(&badge, -1, -1), "(-1,-1) 不命中");
        t_true(!ui_rect_hit(NULL, 756, 44), "NULL 矩形不命中");

        cand_rect_t zero = { 0, 0, 0, 0 };
        t_true(!ui_rect_hit(&zero, 0, 0), "零尺寸永不命中");
    }

    /* ================= 6. 极端小屏：宁可不可点，也不要负坐标 ================= */
    {
        const cand_rect_t b1 = ui_mic_badge_rect(40, 40);
        t_eq_int(b1.w, 0, "装不下时角标宽 = 0（不可点）");
        t_eq_int(b1.h, 0, "装不下时角标高 = 0");
        t_eq_int(b1.x, 0, "装不下时 x = 0（不返回负数）");
        t_true(!ui_rect_hit(&b1, 0, 0), "零尺寸角标不命中");

        const cand_rect_t r1 = ui_hint_bar_rect(800, 20);
        t_eq_int(r1.w, 0, "屏高不够时横条宽 = 0");
        t_eq_int(r1.x, 0, "屏高不够时横条 x = 0");

        /* 刚好装下：64 + 2*12 = 88 */
        const cand_rect_t b2 = ui_mic_badge_rect(88, 88);
        t_eq_int(b2.w, UI_MIC_BADGE_SIZE, "刚好 88 宽时角标成立");
        t_eq_int(b2.x, 12, "刚好装下时 x = 12");

        const cand_rect_t b3 = ui_mic_badge_rect(87, 480);
        t_eq_int(b3.w, 0, "差 1px 就作废（边界严格）");
    }

    return t_summary();
}
