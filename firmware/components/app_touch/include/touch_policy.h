/**
 * touch_policy.h — 触摸坐标到语义动作的纯逻辑
 *
 * 为什么单独一层：真机上「点了没反应」「滑了半屏还是第一页」这类问题，
 * 九成是坐标到动作的判据写错（阈值、方向、命中的是页内下标还是总下标）。
 * 这些判据不需要面板就能验，所以不该埋在 GT1151 的 bring-up 里。
 *
 * 本层不读面板、不发事件、不写全局：只把 (坐标 + 候选条) 变成 (动作)。
 * 发事件与翻页由 `app_touch.c` 做 —— 那是副作用，不是判断。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_event.h" /* APP_BROWSE_DIR_*：EV_PHOTO_BROWSE 的方向语义 */
#include "cand_layout.h"
#include "ui_geom.h"   /* ui_confirm_hit_t：确认弹窗的命中结果类型由几何层定义 */

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TOUCH_ACT_NONE = 0,
    TOUCH_ACT_SELECT,   /* 点中某个候选；index 是**总下标** */
    TOUCH_ACT_PAGE_NEXT,
    TOUCH_ACT_PAGE_PREV,
    /**
     * 观看态轻触照片 → 召回上一轮候选（重新进入选择态）。
     *
     * 为什么需要它：点选之后条子退场，但候选表还在。没有召回入口，
     * 用户想改挑另一张就只能重新说一遍话 —— 而这台设备的主要用户是老人。
     */
    TOUCH_ACT_RECALL
} touch_act_t;

typedef struct {
    touch_act_t act;
    uint8_t     index; /* 仅 SELECT 有意义 */
} touch_action_t;

/**
 * 单击。
 *
 * `selecting` 决定这个坐标现在意味着什么，因为**同一点在不同态下语义相反**：
 *
 *   选择态：条子在屏上 → 点条子 = 选这张；点照片区 = 不做动作（防止手滑退出）。
 *   观看态：条子不在屏上 → 那 96px 本来就是照片，点哪儿都算「轻触照片」= 召回。
 *
 * 这个参数不能省。只用 `strip->visible` 判的后果是：条子隐藏后底部 96px
 * 仍按格子命中，用户点一下照片底部就静悄悄换了张图 —— 屏幕上看不到任何原因。
 *
 * 候选 ≤1 张（`strip->visible == false`）时一律 NONE：没有可挑也没有可召回的东西，
 * 悄悄选中一张用户没点的图比不响应更糟。
 */
touch_action_t touch_policy_tap(const cand_strip_t *strip, bool selecting,
                                int16_t x, int16_t y);

/**
 * 滑动。
 *
 * 翻的是候选**页**，所以：
 *   - 观看态一律不翻（`selecting == false`）：相框不该被随手一滑换掉照片；
 *   - 起点在候选条上不判翻页（那里是点选区，误触会让用户翻走刚看到的候选）；
 *   - 水平位移不足 CAND_SWIPE_MIN_PX 不翻（手指抖动）；
 *   - 明显偏竖直不翻（那是照片区将来的手势，不是翻页）；
 *   - 只有一页时也不翻：发一个翻不动的动作，屏上什么都不变，用户以为卡了。
 *
 * 方向：左滑（x1 < x0）→ 下一页；右滑 → 上一页。与「内容向左走 = 看后面的」一致。
 */
touch_action_t touch_policy_swipe(const cand_strip_t *strip, bool selecting,
                                  int16_t x0, int16_t y0,
                                  int16_t x1, int16_t y1);

/**
 * 点的是不是麦克风角标（右上角 64×64，几何来自 app_core/ui_geom.h）。
 *
 * 为什么它需要独立一个判据函数：角标是**唯一常驻、与场景无关**的触摸目标 ——
 * 配对页上也要能点（未绑定的设备默认静音，而配对页原本没有任何地方能开麦）。
 * 把它混进 touch_policy_tap 会让「点选候选」和「切静音」共用一条返回值，
 * 调用方还得再判一次"这次命中到底是哪一个"。
 *
 * 命中与绘制必须是**同一个矩形**：display 用 `ui_mic_badge_rect()` 摆控件，
 * 这里用同一个函数判命中，所以「看起来的角标」与「点得到的角标」不可能差开。
 */
bool touch_policy_mic_badge(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y);

/**
 * 点在 Wi-Fi 角标上意味着什么。
 *
 * 判定顺序即产品规则：
 *   1. 不在矩形内 → NONE；
 *   2. `paired == false` → PROV_HINT：只回原配网引导，**绝不**进扫描；
 *   3. 已绑定 → OPEN：无论当前是否联网，都允许打开 Wi-Fi 设置。
 *
 * 几何来自 `ui_wifi_badge_rect()`，与 display 摆位同源；paired 由调用方从
 * app_state 快照传入。
 */
typedef enum {
    TOUCH_WIFI_NONE = 0,   /* 没点中角标：后续手势照常解释 */
    TOUCH_WIFI_OPEN,       /* 已绑定：打开 Wi-Fi 设置 */
    TOUCH_WIFI_PROV_HINT   /* 未绑定：回原配网引导 */
} touch_wifi_action_t;

touch_wifi_action_t touch_policy_wifi_badge(int16_t screen_w, int16_t screen_h,
                                            int16_t x, int16_t y, bool paired);

/**
 * Wi-Fi 覆盖页右上角「返回」按钮是否命中。
 *
 * 命中直接复用 ui_wifi_back_hit()，而它与 display 摆位用的 ui_wifi_back_rect()
 * 是同一个矩形 —— 画与判不可能差开。是否处于覆盖页由调用方用
 * app_scene_is_wifi_overlay() 决定；本层只回答「这个坐标是不是返回键」，
 * 不枚举场景，以免照片页右上角的 Wi-Fi 角标被误判成返回。
 */
bool touch_policy_wifi_back(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y);

/**
 * Wi-Fi 覆盖页扫描态（app_scene_is_wifi_scan() 判定的那一页）的「再扫一次」是否命中。
 *
 * 命中直接复用 ui_wifi_retry_hit()（与 display 摆位同源）。场景闸门在 app_touch：
 * 只有 app_scene_is_wifi_scan() 为真时才允许把这块坐标解释成重扫 ——
 * 列表页 / 密码页同一块是列表行 / 键盘，本层不枚举场景，避免重扫被误触。
 */
bool touch_policy_wifi_retry(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y);

/** Wi-Fi 扫描列表的行命中：仅返回可见的 12 行下标，不依赖 LVGL 对象。 */
int16_t touch_policy_wifi_list_row(int16_t screen_w, int16_t screen_h,
                                   int16_t x, int16_t y);

/* -------------------------------------------------------------------------
 * 长按
 *
 * 用途只有一个：给「解除绑定」这类不可撤销的操作留一个**不用看得见的入口**。
 * 相框界面没有菜单、没有设置页，一旦绑到别人的微信号，原主人就再也进不去 ——
 * 长按是实物设备唯一可靠的自救手势。
 *
 * 三段判定，全部由本函数给出（触摸层只负责在按住期间反复调用并上报变化）：
 *   0            → NONE：还不该有任何反馈
 *   ≥HINT_MS     → HINT：屏上出现「继续按住」，让用户知道手别松
 *   ≥FIRE_MS     → FIRE：请求弹出确认框
 *
 * 手指位移超过 SLOP 一律回 NONE：那是滑动或想点别处，不是按住。
 * 尤其「按住候选条再滑走」在相框上很常见，若把它判成长按，
 * 用户翻页翻到一半就会突然看到解绑弹窗。
 * ---------------------------------------------------------------------- */
#define TOUCH_HOLD_HINT_MS  1200U
#define TOUCH_HOLD_FIRE_MS  3000U
#define TOUCH_HOLD_SLOP_PX    24

typedef enum {
    TOUCH_HOLD_NONE = 0,
    TOUCH_HOLD_HINT,
    TOUCH_HOLD_FIRE
} touch_hold_t;

/** 按住时长 + 当前位移 → 该处于哪一段。x1/y1 是**此刻**的触点（不是抬手点） */
touch_hold_t touch_policy_hold(uint32_t hold_ms,
                               int16_t x0, int16_t y0,
                               int16_t x1, int16_t y1);

/**
 * 确认弹窗里点到了什么。
 *
 * 逻辑本体在 ui_geom（几何与命中同源），这里只是把「坐标 → 语义」这一步收进
 * 本模块，和 tap / swipe / mic_badge 保持一致：触摸层任何时候都只问
 * 「这个坐标意味着什么」，不自己判断按钮在哪儿。
 */
uint8_t touch_policy_confirm(int16_t screen_w, int16_t screen_h, int16_t x, int16_t y);

/* -------------------------------------------------------------------------
 * 观看态左右滑 = 浏览已缓存的照片
 *
 * 上一节的 touch_policy_swipe 是**选择态**的翻页（翻候选条），观看态一律 NONE ——
 * 那条规则没有变，也不该变（擦屏不该换掉照片）。但「观看态什么都不做」带来的后果是：
 * 缓存里的照片在设备上彻底没有入口，用户滑十几次屏幕也纹丝不动。
 *
 * 所以把「观看态的左右滑」定义成另一个手势：浏览缓存。它是**独立的判据函数**，
 * 不是给 touch_policy_swipe 加分支 —— 两个手势的语义、起点约束、后果完全不同
 * （一个翻候选页、一个换正在看的照片），塞进同一个返回值里迟早有一处判错。
 *
 * 判据：
 *   - 选择态（selecting == true）一律不成立：那时左右滑归候选条翻页，
 *     两条判据同时成立会让一次滑动换两次内容；
 *   - 水平位移 ≥ BROWSE_SWIPE_MIN_PX（48px，与翻页门槛同值：人手一次有效滑动的
 *     下限，低于它的是抖动）；
 *   - 竖直分量不超过水平的一半（2*|dy| > |dx| 就否定）：斜着划多半是想点别处。
 *
 * 返回：APP_BROWSE_DIR_* 之一；不成立返回 -1。方向与「内容向左走 = 看更旧的」一致：
 *   左滑（dx < 0）→ 下一张（更旧）；右滑 → 上一张（更新）。
 */
#define BROWSE_SWIPE_MIN_PX 48

int swipe_to_browse(int16_t dx, int16_t dy, bool selecting);

#ifdef __cplusplus
}
#endif
