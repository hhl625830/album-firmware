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
        t_eq_int(s9p1.per_page, 4, "第 2 页 4 格（整组居中，x0=80）");
        t_eq_int(s9p0.strip_y, 384, "条带顶边 = 480 - 96");
        t_eq_int(s9p0.cell_w, 160, "格宽 800/5");
        t_eq_int(s9p0.cell_h, 96, "格高 5:3");
    }

    /* ================= 2. 点选：返回总下标 ================= */
    {
        /* 第 1 页每格的格心 */
        t_eq_int(touch_policy_tap(&s9p0, true, 80, 432).index, 0, "第 1 格 → 0");
        t_eq_int(touch_policy_tap(&s9p0, true, 240, 432).index, 1, "第 2 格 → 1");
        t_eq_int(touch_policy_tap(&s9p0, true, 720, 432).index, 4, "第 5 格 → 4");

        /* 第 2 页第 1 格必须是 5，不是 0：这是「页内下标 vs 总下标」的经典错 */
        const touch_action_t a = touch_policy_tap(&s9p1, true, 80, 432);
        t_eq_int(a.act, TOUCH_ACT_SELECT, "第 2 页格子可点");
        t_eq_int(a.index, 5, "第 2 页第 1 格 → 总下标 5（不是 0）");
        t_eq_int(touch_policy_tap(&s9p1, true, 560, 432).index, 8, "第 2 页第 4 格 → 8");
    }

    /* ================= 3. 点选：不该响的地方一律 NONE ================= */
    {
        t_eq_int(touch_policy_tap(&s9p0, true, 400, 200).act, TOUCH_ACT_NONE,
                 "选择态点照片区不动（防止误触把整条撤掉）");
        t_eq_int(touch_policy_tap(&s9p0, true, -5, 432).act, TOUCH_ACT_NONE, "左边界外");
        t_eq_int(touch_policy_tap(&s9p0, true, 400, 383).act, TOUCH_ACT_NONE, "条带上沿之上 1px");
        t_eq_int(touch_policy_tap(&s9p0, true, 400, 479).act, TOUCH_ACT_SELECT,
                 "条带最下一行仍有效");

        /* 最后一页只有 4 格（居中 80..719）：右侧 80px 空白不能顺延出第 5 张 */
        t_eq_int(touch_policy_tap(&s9p1, true, 760, 432).act, TOUCH_ACT_NONE,
                 "末页右侧空白不算命中（否则会点出第 9 张）");

        /* 单张/空：没有条就什么都点不到，也召回不出东西 */
        const cand_strip_t one = strip_of(1, 0);
        const cand_strip_t zero = strip_of(0, 0);
        t_eq_int(touch_policy_tap(&one, true, 80, 432).act, TOUCH_ACT_NONE,
                 "单张不画条，点了也没有候选");
        t_eq_int(touch_policy_tap(&zero, true, 80, 432).act, TOUCH_ACT_NONE, "无候选不响应");
        t_eq_int(touch_policy_tap(NULL, true, 80, 432).act, TOUCH_ACT_NONE, "NULL 条不崩");
    }

    /* ================= 3b. 观看态：轻触照片 = 召回，不是选图 =================
     *
     * 这一节钉的是最危险的一类回归：条子被隐藏后（selecting=false）若仍按
     * 格子命中，用户点一下照片底部就会静悄悄换一张图，而屏幕上找不到任何原因。
     */
    {
        /* 底部那 96px 条子没画，此刻它就是照片 → 召回 */
        t_eq_int(touch_policy_tap(&s9p0, false, 80, 432).act, TOUCH_ACT_RECALL,
                 "观看态点照片底部 → 召回（不是选中第 0 张）");
        t_eq_int(touch_policy_tap(&s9p0, false, 400, 200).act, TOUCH_ACT_RECALL,
                 "观看态点照片中部 → 召回");
        t_eq_int(touch_policy_tap(&s9p0, false, 400, 432).act, TOUCH_ACT_RECALL,
                 "观看态点条带原位置也是召回");

        /* 没有候选时不能召回：begin 会被拒，屏上不该有任何反应 */
        const cand_strip_t one = strip_of(1, 0);
        t_eq_int(touch_policy_tap(&one, false, 400, 200).act, TOUCH_ACT_NONE,
                 "只有 1 张：没有可召回的东西");
        t_eq_int(touch_policy_tap(NULL, false, 400, 200).act, TOUCH_ACT_NONE, "NULL 条不崩");
    }

    /* ================= 4. 滑动翻页 ================= */
    {
        const touch_action_t l = touch_policy_swipe(&s9p0, true, 600, 200, 300, 210);
        t_eq_int(l.act, TOUCH_ACT_PAGE_NEXT, "左滑 → 下一页");

        const touch_action_t r = touch_policy_swipe(&s9p1, true, 300, 200, 600, 210);
        t_eq_int(r.act, TOUCH_ACT_PAGE_PREV, "右滑 → 上一页");

        /* 阈值：48px 才算 */
        t_eq_int(touch_policy_swipe(&s9p0, true, 600, 200, 560, 200).act, TOUCH_ACT_NONE,
                 "位移 40px 不足阈值");
        t_eq_int(touch_policy_swipe(&s9p0, true, 600, 200, 552, 200).act, TOUCH_ACT_PAGE_NEXT,
                 "位移 48px 正好达阈值");
    }

    /* ================= 5. 滑动：不该翻的情形 ================= */
    {
        /* 观看态一律不翻：相框不该被「擦一下屏幕」换掉照片 */
        t_eq_int(touch_policy_swipe(&s9p0, false, 600, 200, 300, 210).act, TOUCH_ACT_NONE,
                 "观看态左滑不翻页");

        /* 偏竖直：dx=60 dy=100，2*ady > adx */
        t_eq_int(touch_policy_swipe(&s9p0, true, 400, 100, 460, 200).act, TOUCH_ACT_NONE,
                 "偏竖直不翻页");
        /* 45° 边界：dx=100 dy=50 → 2*50 == 100，不算超过，仍翻 */
        t_eq_int(touch_policy_swipe(&s9p0, true, 400, 100, 300, 150).act, TOUCH_ACT_PAGE_NEXT,
                 "45° 以内仍算水平滑动");

        /* 起点落在候选条上：那是点选区，误触不该把条子翻走 */
        t_eq_int(touch_policy_swipe(&s9p0, true, 700, 430, 200, 430).act, TOUCH_ACT_NONE,
                 "从候选条上起手的横滑不翻页");

        /* 只有一页：发了动作也翻不动，等于让用户以为卡住 */
        const cand_strip_t s5 = strip_of(5, 0);
        t_eq_int(touch_policy_swipe(&s5, true, 600, 200, 300, 200).act, TOUCH_ACT_NONE,
                 "只有一页不产生翻页动作");

        const cand_strip_t one = strip_of(1, 0);
        t_eq_int(touch_policy_swipe(&one, true, 600, 200, 300, 200).act, TOUCH_ACT_NONE,
                 "无条时不翻页");
        t_eq_int(touch_policy_swipe(NULL, true, 600, 200, 300, 200).act, TOUCH_ACT_NONE,
                 "NULL 条不崩");
    }

    /* ================= 6. 翻页后的点击仍然落在正确的总下标 ================= */
    {
        /* 模拟：第 1 页左滑到第 2 页，然后点第 3 格 */
        cand_strip_t cur = s9p0;
        const touch_action_t sw = touch_policy_swipe(&cur, true, 600, 200, 300, 200);
        t_eq_int(sw.act, TOUCH_ACT_PAGE_NEXT, "翻到下一页");

        cur = strip_of(9, 1);
        t_eq_int(touch_policy_tap(&cur, true, 400, 432).index, 7, "第 2 页第 3 格 → 总下标 7");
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
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 756, 100), "角标中心命中");
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 724, 68), "角标左上角命中（闭）");
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 787, 131), "角标右下内侧命中");

        t_true(!touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 788, 100), "右边界外（开）不命中");
        t_true(!touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 756, 132), "下边界外不命中");
        t_true(!touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 700, 100), "角标左侧不命中");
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
        t_true(touch_policy_mic_badge(CAND_PANEL_W, CAND_PANEL_H, 756, 100), "配对页同一坐标也命中");

        /* 极端小屏：装不下就不可点，且不返回负坐标导致的假命中 */
        t_true(!touch_policy_mic_badge(40, 40, 0, 0), "小屏角标不可点");
        t_true(!touch_policy_mic_badge(0, 0, 756, 44), "0×0 屏不命中");
    }

    /* ================= 7b. Wi-Fi 角标入口与 paired 闸门 =================
     *
     * 已绑定时点击可打开 Wi-Fi 设置；未绑定时只回原配网引导。
     * 几何是 ui_wifi_badge_rect() 的 800×480 值 (744,12,44,44)，中心 (766,34)。
     */
    {
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, 766, 34, true),
                 TOUCH_WIFI_OPEN, "已绑定 + Wi-Fi 图标 → 打开设置");
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, 766, 34, false),
                 TOUCH_WIFI_PROV_HINT, "灰标 + 未绑定 → 只回原引导（A15）");

        /* 边界：与 ui_rect_hit 同一套半开区间 */
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, 744, 12, true),
                 TOUCH_WIFI_OPEN, "左上角（闭）命中");
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, 788, 34, true),
                 TOUCH_WIFI_NONE, "右边界（开）不命中");
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, 766, 56, true),
                 TOUCH_WIFI_NONE, "下边界（开）不命中");
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, 700, 34, true),
                 TOUCH_WIFI_NONE, "左侧空白不命中");
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, -1, -1, true),
                 TOUCH_WIFI_NONE, "(-1,-1) 不命中");

        /* 小屏装不下 → 不可点，不能因为几何返回零尺寸就默认成 OPEN */
        t_eq_int(touch_policy_wifi_badge(40, 40, 0, 0, true),
                 TOUCH_WIFI_NONE, "小屏 Wi-Fi 角标不可点");
        t_eq_int(touch_policy_wifi_badge(800, 55, 766, 34, true),
                 TOUCH_WIFI_NONE, "屏高不足 Wi-Fi 角标不可点");

        /* 与麦克风角标中心不抢同一次触摸：麦克风中心在 Wi-Fi 下方 */
        t_eq_int(touch_policy_wifi_badge(CAND_PANEL_W, CAND_PANEL_H, 756, 100, true),
                 TOUCH_WIFI_NONE, "麦克风中心不落入 Wi-Fi 命中区");
    }

    /* ================= 7c. A10：覆盖页右上角返回键（与角标同址） =================
     * 只有 app_touch 先过 app_scene_is_wifi_overlay() 才允许把这块区域解释成返回；
     * 这里只钉坐标判据：照片页同位置仍归 Wi-Fi 角标，不在此函数里判场景。 */
    {
        t_true(touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, 766, 34),
               "Wi-Fi 角标中心命中返回键");
        t_true(touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, 744, 12),
               "返回键左上角（闭）命中");
        t_true(!touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, 788, 34),
               "返回键右边界（开）不命中");
        t_true(!touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, 766, 56),
               "返回键下边界（开）不命中");
        t_true(!touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, 756, 100),
               "麦克风中心不落入返回键");
        t_true(!touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, 400, 240),
               "屏幕中央不命中返回键");
        t_true(!touch_policy_wifi_back(CAND_PANEL_W, CAND_PANEL_H, -1, -1),
               "(-1,-1) 不命中返回键");
        t_true(!touch_policy_wifi_back(40, 40, 0, 0), "小屏返回键不可点");
        t_true(!touch_policy_wifi_back(800, 55, 766, 34), "屏高不足返回键不可点");
    }

    /* ================= 7d. A8/A13：扫描态「再扫一次」 =================
     * 场景闸门（app_scene_is_wifi_scan）在 app_touch；这里只钉坐标判据。 */
    {
        t_true(touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, 400, 182),
               "重扫按钮中心命中");
        t_true(touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, 280, 150),
               "重扫按钮左上角（闭）命中");
        t_true(touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, 519, 213),
               "重扫按钮右下内侧命中");
        t_true(!touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, 520, 182),
               "重扫按钮右边界（开）不命中");
        t_true(!touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, 400, 214),
               "重扫按钮下边界（开）不命中");
        t_true(!touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, 766, 34),
               "返回键不落入重扫按钮");
        t_true(!touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, 400, 240),
               "键盘区不落入重扫按钮");
        t_true(!touch_policy_wifi_retry(CAND_PANEL_W, CAND_PANEL_H, -1, -1),
               "(-1,-1) 不命中重扫");
        t_true(!touch_policy_wifi_retry(40, 40, 0, 0), "小屏重扫不可点");
        t_true(!touch_policy_wifi_retry(800, 200, 400, 182), "屏高不足重扫不可点");
    }

    /* ================= 长按（设备端解绑的唯一入口） ================= */
    {
        const int16_t x = 400;
        const int16_t y = 240;

        t_eq_int(touch_policy_hold(0, x, y, x, y), TOUCH_HOLD_NONE, "0ms：无任何反馈");
        t_eq_int(touch_policy_hold(TOUCH_HOLD_HINT_MS - 1, x, y, x, y), TOUCH_HOLD_NONE,
                 "1.2s 之前不提示（普通点按不该闪横条）");
        t_eq_int(touch_policy_hold(TOUCH_HOLD_HINT_MS, x, y, x, y), TOUCH_HOLD_HINT,
                 "满 1.2s 出「继续按住」");
        t_eq_int(touch_policy_hold(TOUCH_HOLD_FIRE_MS - 1, x, y, x, y), TOUCH_HOLD_HINT,
                 "3s 之前仍只是提示");
        t_eq_int(touch_policy_hold(TOUCH_HOLD_FIRE_MS, x, y, x, y), TOUCH_HOLD_FIRE,
                 "满 3s 请求弹确认框");

        /* 位移优先级高于时长：手指移开就不该在那一帧弹出解绑框。
         * 这条钉的是「按住候选条再滑走」——判成长按的话，用户翻页翻到一半
         * 会突然看到不可撤销的弹窗。 */
        t_eq_int(touch_policy_hold(TOUCH_HOLD_FIRE_MS, x, y, (int16_t)(x + TOUCH_HOLD_SLOP_PX + 1), y),
                 TOUCH_HOLD_NONE, "右移超阈值不算按住");
        t_eq_int(touch_policy_hold(TOUCH_HOLD_FIRE_MS, x, y, x, (int16_t)(y + TOUCH_HOLD_SLOP_PX + 1)),
                 TOUCH_HOLD_NONE, "下移超阈值不算按住");
        t_eq_int(touch_policy_hold(TOUCH_HOLD_FIRE_MS, x, y, (int16_t)(x - TOUCH_HOLD_SLOP_PX), y),
                 TOUCH_HOLD_FIRE, "恰好等于阈值仍算按住（边界含在内）");

        /* 确认弹窗命中：触摸层只问「这个坐标意味着什么」，几何归 ui_geom */
        const cand_rect_t ok = ui_confirm_btn_rect(CAND_PANEL_W, CAND_PANEL_H, UI_CONFIRM_HIT_OK);
        t_eq_int(touch_policy_confirm(CAND_PANEL_W, CAND_PANEL_H,
                                      (int16_t)(ok.x + ok.w / 2), (int16_t)(ok.y + ok.h / 2)),
                 UI_CONFIRM_HIT_OK, "确认键中心 → 解除");
        t_eq_int(touch_policy_confirm(CAND_PANEL_W, CAND_PANEL_H, 10, 10),
                 UI_CONFIRM_HIT_NONE, "屏幕左上角 → 不命中");
    }

    /* ================= 观看态左右滑 = 浏览缓存照片 =================
     * 现场表现：用户在照片页滑了十几次，固件每场都收到手势（act=0 strip=0 sel=0），
     * 屏幕纹丝不动 —— 观看态的滑动判据返回 NONE，缓存里的照片没有任何入口。
     * 这条判据的门槛/朝向必须和「翻候选页」严格分开测：两者共用阈值但语义不同，
     * 合在一起写就会在「选择态还该不该换照片」上悄悄判错。 */
    {
        /* 现场实测的一对坐标：x0=508 y0=317 x1=360 y1=343 → dx=-148 dy=26 左滑 */
        t_eq_int(swipe_to_browse(-148, 26, false), APP_BROWSE_DIR_NEXT, "实测左滑 → 下一张（更旧）");
        t_eq_int(swipe_to_browse(148, -26, false), APP_BROWSE_DIR_PREV, "右滑 → 上一张（更新）");

        /* 选择态：左右滑归候选条翻页，不能同时换照片 */
        t_eq_int(swipe_to_browse(-148, 26, true), -1, "选择态不判浏览");
        t_eq_int(swipe_to_browse(148, 0, true), -1, "选择态右滑也不判浏览");

        /* 门槛：48px 含在内，47px 不成立（手指抖动） */
        t_eq_int(swipe_to_browse(-BROWSE_SWIPE_MIN_PX, 0, false), APP_BROWSE_DIR_NEXT,
                 "恰好 48px 算滑动（门槛含在内）");
        t_eq_int(swipe_to_browse(-(BROWSE_SWIPE_MIN_PX - 1), 0, false), -1, "47px 不成立");
        t_eq_int(swipe_to_browse(0, 0, false), -1, "没有位移不成立（那是点击）");

        /* 朝向：明显偏竖直不成立；45° 边界按「水平分量是否占优」一刀切 */
        t_eq_int(swipe_to_browse(-40, 200, false), -1, "竖向滑动不判浏览");
        t_eq_int(swipe_to_browse(-100, 51, false), -1, "2*|dy| 超过 |dx| 不判浏览");
        t_eq_int(swipe_to_browse(-100, 49, false), APP_BROWSE_DIR_NEXT, "刚过一半仍算水平");

        /* int16 极值不溢出：abs(-32768) 在 int16 里是 UB，实现必须先升到 int32 */
        t_eq_int(swipe_to_browse(INT16_MIN, 0, false), APP_BROWSE_DIR_NEXT, "dx=INT16_MIN → NEXT 且不溢出");
        t_eq_int(swipe_to_browse(INT16_MAX, 0, false), APP_BROWSE_DIR_PREV, "dx=INT16_MAX 正常");
    }

    return t_summary();
}
