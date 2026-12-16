/**
 * ui_geom.h — 麦克风角标与顶部提示横条的几何与命中（纯逻辑）
 *
 * 为什么单独一个模块：同 cand_layout.h —— 同一块矩形必须由**同一个人**算。
 * display 拿它决定画在哪儿，touch 拿它判断「用户点的到底是不是麦克风」。
 * 两处各写一遍 800-12-64，只会在改了角标尺寸后出现「画在 724、命中按 736」这种
 * 经典错位，而且只在真机上发现。
 *
 * 布局（800×480，坐标原点左上）：
 *
 *   ┌──────────────────────────────────────────┬────┐
 *   │ 麦克风已关闭 · 点 M 开启       (700×32)      │ Wi │  y 12..44
 *   │                                                │  M │  y 68..132
 *   ├──────────────────────────────────────────┴────┤
 *   │                                                │
 *   │                   照片 / 大字                   │
 *   │                                                │
 *   ├────┬────┬────┬────┬───────────────────────────┤  候选条 96px（y≥384）
 *   │ 0  │ 1  │ 2  │ 3  │            4              │
 *   └────┴────┴────┴────┴───────────────────────────┘
 *
 * 三条几何约束（都由本文件保证，T03 的 host 测试逐条断言）：
 *
 *   1. **角标必须避开候选条**。候选条占满屏幕宽度、底 96px，所以角标只能在顶部。
 *      这也是架构裁定把角标放在**右上角**而不是 PRD §3.4 所写「右下角」的全部理由：
 *      右下角正好落在第 5 个候选格子里，静音图标与「点这张」会抢同一次触摸。
 *   2. **Wi-Fi 角标与横条不重叠**。横条右边界与触摸区域左边缘留有间隔。
 *   3. **横条不压正文**：横条在 y 12..44，正文标题从 y≈120 起，中间留白不动。
 *
 * 本模块只做算术：不读屏幕、不查表、不分配、不碰 LVGL。屏幕尺寸由调用方传入，
 * 只为让 host 上能用 800×480（以及极端小屏）断言。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cand_layout.h" /* cand_rect_t：与候选条共用同一个矩形类型，不另立一套 */

#ifdef __cplusplus
extern "C" {
#endif

/** 麦克风按钮边长（正方形）。 */
#define UI_MIC_BADGE_SIZE 64
/** Wi-Fi 触摸区域边长；图形本身使用紧凑的 LVGL Wi-Fi 字形。 */
#define UI_WIFI_BADGE_SIZE 44
/** 屏幕边缘留白 */
#define UI_EDGE_MARGIN 12
/** 顶部提示横条高度（32px 够放一行 20 号汉字 + 上下各 6px 内边距） */
#define UI_HINT_BAR_H 32

/**
 * 麦克风角标矩形（右侧 Wi-Fi 触摸区域下方）。
 *
 * 尺寸固定，不按屏幕比例缩放。屏幕小于完整堆叠布局时按 0 尺寸返回：
 * 不可点，不返回负数坐标：
 * 负坐标在下游 memset/裁剪里会被静默当成无符号大数，比不可点更难查。
 */
cand_rect_t ui_mic_badge_rect(int16_t screen_w, int16_t screen_h);

/**
 * Wi-Fi 触摸区域（贴右上角，44×44），与麦克风按钮右边缘齐平贴右边距。
 *
 * display 摆 `s_badge_net` 与 touch 判「点的是不是灰标」必须调**同一个函数**：
 * 历史事故是 keypad 绘制 88×56、命中 248×79（`app_display_ui.c:75-80`），
 * 看起来正常、点起来错位。这里不给任何调用方手写偏移的机会。
 */
cand_rect_t ui_wifi_badge_rect(int16_t screen_w, int16_t screen_h);

/**
 * Wi-Fi 配网覆盖页的「返回」按钮（右上角，与 Wi-Fi 角标同位置、同尺寸）。
 *
 * 覆盖页期间角标由 app_scene_shows_wifi_badge() 隐藏，右上角 y=12..56 是空区：
 * 列表从 y=124 起、自绘键盘从 y=248 起，互不重叠。复用角标位置让「点右上角」
 * 在照片页（开 Wi-Fi）与配网页（退出 Wi-Fi）之间保持同一块肌肉记忆。
 *
 * display 用 ui_wifi_back_rect() 摆控件，touch 用 ui_wifi_back_hit() 判命中，
 * 两者共用同一个矩形 —— 和确认弹窗同一纪律，不许各写一遍 800-12-44。
 * 屏幕装不下时按既有约定返回 0 尺寸（不可点，不返回负坐标）。
 */
cand_rect_t ui_wifi_back_rect(int16_t screen_w, int16_t screen_h);

/** 「返回」按钮命中：半开区间，判据与 ui_rect_hit 完全相同。 */
bool ui_wifi_back_hit(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y);

/**
 * Wi-Fi 配网覆盖页扫描态（SCENE_WIFI_SCAN：搜索中 / 没找到 / 出问题）的
 * 「再扫一次」按钮（240×64，居中，y=150）。
 *
 * 为什么必须有这一块：A8/A13 的文案写着「再扫一次或点返回」，如果屏上只有返回，
 * 用户遇到空列表/失败只能退出重进 —— 文案承诺的出口不能只是话。
 *
 * 只属于 SCAN 态：此时列表（y≥124）与键盘（y≥248）都没画，y=150..214 是空的；
 * 列表页 / 密码页同一坐标是列表行 / 键盘，所以场景闸门必须在 app_touch
 * （app_scene_is_wifi_scan()），不能只靠坐标。display 用本函数摆控件，
 * touch 用 ui_wifi_retry_hit() 判命中，同一块矩形不许各写一遍。
 */
#define UI_WIFI_RETRY_W 240
#define UI_WIFI_RETRY_H 64
#define UI_WIFI_RETRY_Y 150

cand_rect_t ui_wifi_retry_rect(int16_t screen_w, int16_t screen_h);

/** 「再扫一次」命中：半开区间，与 ui_rect_hit 同判据；小屏作废返回 false。 */
bool ui_wifi_retry_hit(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y);

/**
 * 顶部提示横条矩形（静音 / 麦克风故障）。
 *
 * 宽度 = 屏宽 - 角标 - 3×留白，右边界与角标左边界之间留 12px 空隙，
 * 让「横条」与「角标」在视觉上是两块东西（一个是说明，一个是开关）。
 */
cand_rect_t ui_hint_bar_rect(int16_t screen_w, int16_t screen_h);

/**
 * 半开区间命中：[x, x+w) × [y, y+h)。
 *
 * 与 cand_strip_hit 同一套判据（左闭右开），这样手指落在两块的公共边界上时，
 * 「角标」与「候选格」不会同时命中 —— 同一次触摸只能有一个解释。
 * r 为 NULL 或尺寸非正一律返回 false。
 */
bool ui_rect_hit(const cand_rect_t *r, int16_t x, int16_t y);

/* -------------------------------------------------------------------------
 * 确认弹窗（「解除绑定？」）
 *
 * 为什么需要一组共享几何：这是本工程第一个**带按钮**的界面。按钮的「画在哪儿」
 * 与「点得到哪儿」一旦各写一遍，就会出现「看着按了取消，实际解绑了」——
 * 对一个不可撤销的操作来说，这类错位不是体验问题，是数据问题。
 * 所以 display 用 ui_confirm_btn_rect() 摆控件，touch 用 ui_confirm_hit() 判命中，
 * 两者调的是同一个函数、同一对屏幕尺寸。
 * ---------------------------------------------------------------------- */

/** 弹窗面板尺寸（800×480 上居中）。520×240 够放两行说明 + 一排按钮 */
#define UI_CONFIRM_W        520
#define UI_CONFIRM_H        240
/** 按钮尺寸与间距：200×64 是食指可点下限（与麦克风角标 64 同档） */
#define UI_CONFIRM_BTN_W    200
#define UI_CONFIRM_BTN_H     64
#define UI_CONFIRM_BTN_GAP   40
/** 按钮距面板底边的留白 */
#define UI_CONFIRM_BTN_PAD   32

typedef enum {
    UI_CONFIRM_HIT_NONE = 0,
    UI_CONFIRM_HIT_CANCEL,
    UI_CONFIRM_HIT_OK
} ui_confirm_hit_t;

/** 面板矩形。屏幕装不下时返回 0 尺寸（不可点），不返回负坐标 */
cand_rect_t ui_confirm_panel_rect(int16_t screen_w, int16_t screen_h);

/**
 * 按钮矩形。which 只接受 UI_CONFIRM_HIT_CANCEL / UI_CONFIRM_HIT_OK；
 * 传 NONE 返回 0 尺寸。取消在左、确认在右 —— 与系统弹窗一致，
 * 而且把不可撤销的那个放在右手边「顺手位置」之外的位置更容易被想清楚。
 */
cand_rect_t ui_confirm_btn_rect(int16_t screen_w, int16_t screen_h, ui_confirm_hit_t which);

/** 点中了哪个按钮（含面板外的空白：返回 NONE，弹窗保持不动） */
ui_confirm_hit_t ui_confirm_hit(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y);

#ifdef __cplusplus
}
#endif
