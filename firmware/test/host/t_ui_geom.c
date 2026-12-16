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
        /* 麦克风按钮在右侧 Wi-Fi 角标下方。 */
        t_eq_int(badge.x, W - UI_EDGE_MARGIN - UI_MIC_BADGE_SIZE, "角标 x 贴右边距");
        t_eq_int(badge.y, UI_EDGE_MARGIN + UI_WIFI_BADGE_SIZE + UI_EDGE_MARGIN,
                 "麦克风按钮位于 Wi-Fi 角标下方");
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

    /* ================= 2. 横条与麦克风按钮不重叠 ================= */
    {
        t_eq_int(bar.x + bar.w, badge.x - UI_EDGE_MARGIN, "横条右边界 = 角标左边界 - 留白");
        t_true(!overlap(bar, badge), "横条与麦克风按钮无交集");
    }

    /* ================= 3. 角标完全在屏幕内 ================= */
    {
        t_true(badge.x >= 0 && badge.y >= 0, "麦克风按钮左上不出屏");
        t_true(badge.x + badge.w <= W, "麦克风按钮右边不出屏");
        t_true(badge.y + badge.h <= H, "麦克风按钮下边不出屏");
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
        t_true(ui_rect_hit(&badge, 756, 100), "角标中心可点");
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

    /* ================= 5b. V1.9 T34：Wi-Fi 角标共享几何 =================
     *
     * 绘制（app_display_ui.c place_badges）与命中（touch_policy_wifi_badge）
     * 都调 ui_wifi_badge_rect()，所以这里钉死它的每个字段：
     * 800×480 = (744,12,44,44)，贴右上角并与麦克风按钮右边缘齐平。
     * 再穷举与麦克风/横条/降级/新照/候选条五者的不相交，以及小屏作废。
     */
    {
        const cand_rect_t wifi = ui_wifi_badge_rect(W, H);
        t_eq_int(wifi.x, 744, "Wi-Fi 角标 x 贴右边距（右缘与麦克风齐平）");
        t_eq_int(wifi.y, UI_EDGE_MARGIN, "Wi-Fi 角标 y 贴上边距");
        t_eq_int(wifi.w, UI_WIFI_BADGE_SIZE, "Wi-Fi 角标宽 = 44（与绘制一致）");
        t_eq_int(wifi.h, UI_WIFI_BADGE_SIZE, "Wi-Fi 角标高 = 44（与绘制一致）");
        t_eq_int(wifi.x + wifi.w, badge.x + badge.w,
                 "Wi-Fi 与麦克风右边缘齐平，不另写常量");
        t_eq_int(badge.y, wifi.y + wifi.h + UI_EDGE_MARGIN,
                 "麦克风按钮位于 Wi-Fi 角标下方");

        t_true(!overlap(wifi, badge), "Wi-Fi 与麦克风角标不重叠");
        t_true(!overlap(wifi, bar), "Wi-Fi 与顶部横条不重叠");

        /* 降级角标 (648,140,140,32)、新照角标 (756,180,32,32)：
         * 与 display 当前布局一致；麦克风下方留 8px 缝。 */
        const cand_rect_t degraded = { 648, 140, 140, 32 };
        const cand_rect_t new_photo = { 756, 180, 32, 32 };
        t_true(!overlap(wifi, degraded), "Wi-Fi 与降级角标不重叠");
        t_true(!overlap(wifi, new_photo), "Wi-Fi 与新照角标不重叠");
        t_eq_int(degraded.y - (badge.y + badge.h), 8, "麦克风与降级角标留 8px 缝");

        /* Wi-Fi 角标 vs 候选条全组合：和麦克风一样，不能抢同一次触摸 */
        int checked = 0;
        for (uint8_t count = 2; count <= 9; count++) {
            for (uint8_t page = 0; page <= 1; page++) {
                const cand_strip_t s = cand_strip_layout(count, page, W, H);
                if (!s.visible) {
                    continue;
                }
                checked++;
                for (int i = 0; i < s.per_page; i++) {
                    if (s.cell[i].w <= 0 || s.cell[i].h <= 0) {
                        continue;
                    }
                    t_true(!overlap(wifi, s.cell[i]), "Wi-Fi 角标不与任何候选格相交");
                }
            }
        }
        t_true(checked >= 14, "Wi-Fi 角标覆盖 ≥14 个 (count,page) 组合");

        /* 命中边界与 ui_rect_hit 同一套半开区间 */
        t_true(ui_rect_hit(&wifi, 766, 34), "Wi-Fi 角标中心可点");
        t_true(ui_rect_hit(&wifi, wifi.x, wifi.y), "左上角（闭）可点");
        t_true(!ui_rect_hit(&wifi, wifi.x + wifi.w, wifi.y), "右边界（开）不可点");
        t_true(!ui_rect_hit(&wifi, wifi.x, wifi.y + wifi.h), "下边界（开）不可点");

        /* Wi-Fi 顶部区域可以独立放下，麦克风按钮要求完整的竖向堆叠。 */
        const cand_rect_t w40 = ui_wifi_badge_rect(40, 40);
        t_eq_int(w40.w, 0, "40×40 屏 Wi-Fi 宽 = 0");
        t_eq_int(w40.x, 0, "小屏不返回负坐标");
        t_true(!ui_rect_hit(&w40, 0, 0), "零尺寸 Wi-Fi 不命中");

        const cand_rect_t wshort = ui_wifi_badge_rect(800, 55);
        t_eq_int(wshort.w, 0, "屏高 55 装不下顶部 Wi-Fi 角标 → 作废");
        const cand_rect_t wfit = ui_wifi_badge_rect(800, 56);
        t_eq_int(wfit.w, UI_WIFI_BADGE_SIZE, "屏高 56 刚好装下 Wi-Fi");
    }

    /* ================= 5c. V1.9 A10：覆盖页「返回」键与角标同址 =================
     *
     * 覆盖页期间 Wi-Fi 角标隐藏，右上角 y=12..56 的可点区域改作返回出口。
     * 画（app_display_ui build_wifi）与判（touch_policy_wifi_back）都走这一组函数，
     * 这里钉死它与列表行区（y≥124）、自绘键盘区（y≥248）互不相交 ——
     * 一旦相交，用户在列表页点「返回」会顺带选网，或者在密码页误触按键。
     */
    {
        const cand_rect_t wifi = ui_wifi_badge_rect(W, H);
        const cand_rect_t back = ui_wifi_back_rect(W, H);
        t_eq_int(back.x, wifi.x, "返回键与 Wi-Fi 角标同 x（复用角标水平位置）");
        t_eq_int(back.y, UI_EDGE_MARGIN, "返回键 y = 12");
        t_eq_int(back.w, UI_WIFI_BADGE_SIZE, "返回键宽 = 44");
        t_eq_int(back.h, UI_WIFI_BADGE_SIZE, "返回键高 = 44");
        t_true(back.x >= 0 && back.y >= 0 &&
               back.x + back.w <= W && back.y + back.h <= H, "返回键完全在屏内");
        t_true(!overlap(back, badge), "返回键与麦克风角标不重叠");

        /* display 的列表 12 行×28px 从 y=124 起；wifi_kbd 从 y=248 起。 */
        const cand_rect_t list_area = { UI_EDGE_MARGIN, 124,
                                        W - 2 * UI_EDGE_MARGIN, 12 * 28 };
        const cand_rect_t kbd_area  = { 0, 248, W, H - 248 };
        t_true(!overlap(back, list_area), "返回键不与列表行区（y≥124）相交");
        t_true(!overlap(back, kbd_area), "返回键不与键盘区（y≥248）相交");

        t_true(ui_wifi_back_hit(W, H, (int16_t)(back.x + back.w / 2),
                                (int16_t)(back.y + back.h / 2)), "返回键中心命中");
        t_true(ui_wifi_back_hit(W, H, back.x, back.y), "左上角（闭）命中");
        t_true(ui_wifi_back_hit(W, H, (int16_t)(back.x + back.w - 1),
                                (int16_t)(back.y + back.h - 1)), "右下内侧命中");
        t_true(!ui_wifi_back_hit(W, H, (int16_t)(back.x + back.w), back.y),
               "右边界（开）不命中");
        t_true(!ui_wifi_back_hit(W, H, back.x, (int16_t)(back.y + back.h)),
               "下边界（开）不命中");
        t_true(!ui_wifi_back_hit(W, H, 400, 240), "屏幕中央不命中返回");
        t_true(!ui_wifi_back_hit(W, H, -1, -1), "(-1,-1) 不命中返回");

        const cand_rect_t tiny = ui_wifi_back_rect(40, 40);
        t_eq_int(tiny.w, 0, "小屏返回键宽 = 0（不可点）");
        t_eq_int(tiny.h, 0, "小屏返回键高 = 0（不可点）");
        t_eq_int(tiny.x, 0, "小屏返回键 x = 0（不返回负坐标）");
        t_true(!ui_wifi_back_hit(40, 40, 0, 0), "小屏上点 (0,0) 不命中返回");
        t_eq_int(ui_wifi_back_rect(800, 55).w, 0, "屏高 55 装不下返回键 → 作废");
    }

    /* ================= 5d. V1.9 A8/A13：扫描态「再扫一次」按钮 =================
     * 只在 SCAN 态出现（此时列表行与键盘都没画）；几何与命中同源。
     * 与返回键、标题/状态文字区（y<124）互不相交；不能压到键盘起点 y=248。
     */
    {
        const cand_rect_t retry = ui_wifi_retry_rect(W, H);
        const cand_rect_t back = ui_wifi_back_rect(W, H);
        t_eq_int(retry.w, UI_WIFI_RETRY_W, "重扫按钮宽 = 240");
        t_eq_int(retry.h, UI_WIFI_RETRY_H, "重扫按钮高 = 64");
        t_eq_int(retry.x, (W - UI_WIFI_RETRY_W) / 2, "重扫按钮水平居中");
        t_eq_int(retry.y, UI_WIFI_RETRY_Y, "重扫按钮 y = 150");
        t_true(retry.x >= 0 && retry.y >= 0 &&
               retry.x + retry.w <= W && retry.y + retry.h <= H, "重扫按钮完全在屏内");
        t_true(!overlap(retry, back), "重扫按钮不与返回键重叠");
        const cand_rect_t head = { 0, 0, W, 124 };
        t_true(!overlap(retry, head), "重扫按钮不压标题/状态区（y<124）");
        const cand_rect_t kbd_top = { 0, 248, W, H - 248 };
        t_true(!overlap(retry, kbd_top), "重扫按钮不与键盘区（y≥248）相交");
        t_true(ui_wifi_retry_hit(W, H, (int16_t)(retry.x + retry.w / 2),
                                 (int16_t)(retry.y + retry.h / 2)), "重扫按钮中心命中");
        t_true(ui_wifi_retry_hit(W, H, retry.x, retry.y), "左上角（闭）命中");
        t_true(ui_wifi_retry_hit(W, H, (int16_t)(retry.x + retry.w - 1),
                                 (int16_t)(retry.y + retry.h - 1)), "右下内侧命中");
        t_true(!ui_wifi_retry_hit(W, H, (int16_t)(retry.x + retry.w), retry.y),
               "右边界（开）不命中重扫");
        t_true(!ui_wifi_retry_hit(W, H, retry.x, (int16_t)(retry.y + retry.h)),
               "下边界（开）不命中重扫");
        t_true(!ui_wifi_retry_hit(W, H, 766, 34), "右上角返回键不落入重扫按钮");
        t_true(!ui_wifi_retry_hit(W, H, 400, 240), "键盘区（y=240）不落入重扫按钮");
        const cand_rect_t tiny_r = ui_wifi_retry_rect(40, 40);
        t_eq_int(tiny_r.w, 0, "小屏重扫按钮宽 = 0（不可点）");
        t_eq_int(tiny_r.h, 0, "小屏重扫按钮高 = 0（不可点）");
        t_true(!ui_wifi_retry_hit(40, 40, 0, 0), "小屏上点 (0,0) 不命中重扫");
        t_eq_int(ui_wifi_retry_rect(800, 200).w, 0, "屏高 200 装不下重扫按钮 → 作废");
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

        /* 刚好装下：Wi-Fi(44) + 三个边距(36) + 麦克风(64) = 144 高。 */
        const cand_rect_t b2 = ui_mic_badge_rect(88, 144);
        t_eq_int(b2.w, UI_MIC_BADGE_SIZE, "刚好 88 宽时角标成立");
        t_eq_int(b2.x, 12, "刚好装下时 x = 12");
        t_eq_int(b2.y, 68, "堆叠后麦克风 y 正确");

        const cand_rect_t b3 = ui_mic_badge_rect(87, 480);
        t_eq_int(b3.w, 0, "差 1px 就作废（边界严格）");
    }

    /* ================= 确认弹窗（解除绑定） ================= */
    {
        const cand_rect_t p = ui_confirm_panel_rect(W, H);
        t_eq_int(p.w, UI_CONFIRM_W, "弹窗宽 = 520");
        t_eq_int(p.h, UI_CONFIRM_H, "弹窗高 = 240");
        t_eq_int(p.x, (W - UI_CONFIRM_W) / 2, "弹窗水平居中");
        t_eq_int(p.y, (H - UI_CONFIRM_H) / 2, "弹窗垂直居中");
        t_true(p.x >= UI_EDGE_MARGIN && p.y >= UI_EDGE_MARGIN, "弹窗不贴边");
        t_true(p.x + p.w <= W - UI_EDGE_MARGIN, "弹窗右边不出屏");
        t_true(p.y + p.h <= H - UI_EDGE_MARGIN, "弹窗下边不出屏");

        const cand_rect_t bc = ui_confirm_btn_rect(W, H, UI_CONFIRM_HIT_CANCEL);
        const cand_rect_t bo = ui_confirm_btn_rect(W, H, UI_CONFIRM_HIT_OK);

        /* 按钮必须在面板里：出面板就意味着「看得见的一部分没有命中区」 */
        t_true(bc.x >= p.x && bc.x + bc.w <= p.x + p.w, "取消键水平在面板内");
        t_true(bo.x >= p.x && bo.x + bo.w <= p.x + p.w, "解除键水平在面板内");
        t_true(bc.y >= p.y && bc.y + bc.h <= p.y + p.h, "按钮垂直在面板内");
        t_true(!overlap(bc, bo), "两个按钮不重叠");
        t_eq_int(bo.x - (bc.x + bc.w), UI_CONFIRM_BTN_GAP, "两键间距 = 40");
        t_true(bc.x < bo.x, "取消在左、解除在右（与系统弹窗一致）");

        /* 一键一排、水平居中：左右留白相等 */
        const int16_t left  = (int16_t)(bc.x - p.x);
        const int16_t right = (int16_t)(p.x + p.w - (bo.x + bo.w));
        t_eq_int(left, right, "按钮组在面板内水平居中");

        /* 命中：中心点各归各的，键与键之间落空 */
        const int16_t ccx = (int16_t)(bc.x + bc.w / 2);
        const int16_t ccy = (int16_t)(bc.y + bc.h / 2);
        const int16_t ocx = (int16_t)(bo.x + bo.w / 2);
        t_eq_int(ui_confirm_hit(W, H, ccx, ccy), UI_CONFIRM_HIT_CANCEL, "取消键中心命中取消");
        t_eq_int(ui_confirm_hit(W, H, ocx, ccy), UI_CONFIRM_HIT_OK, "解除键中心命中解除");
        t_eq_int(ui_confirm_hit(W, H, W / 2, p.y + 10), UI_CONFIRM_HIT_NONE, "面板标题区不命中任何键");
        /* 边界：左闭右开，键的最右一列像素不属于它 */
        t_eq_int(ui_confirm_hit(W, H, (int16_t)(bc.x + bc.w), ccy), UI_CONFIRM_HIT_NONE,
                 "取消键右边界不算命中（半开区间）");
        t_eq_int(ui_confirm_hit(W, H, (int16_t)(bc.x + bc.w - 1), ccy), UI_CONFIRM_HIT_CANCEL,
                 "取消键最右一列仍命中");

        /* 麦克风角标在弹窗之外：遮罩盖住了它，但几何上不该和按钮抢同一次触摸 */
        t_true(!overlap(badge, bc) && !overlap(badge, bo), "角标与两个按钮都不相交");

        /* 装不下：整块作废，且不返回负坐标 */
        const cand_rect_t small = ui_confirm_panel_rect(500, 200);
        t_eq_int(small.w, 0, "屏装不下时面板宽 = 0");
        t_eq_int(ui_confirm_hit(500, 200, 250, 100), UI_CONFIRM_HIT_NONE, "小屏上点中间不命中");
        const cand_rect_t nb = ui_confirm_btn_rect(W, H, (ui_confirm_hit_t)99);
        t_eq_int(nb.w, 0, "非法 which 返回零尺寸");
    }

    return t_summary();
}
