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

#include "cand_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TOUCH_ACT_NONE = 0,
    TOUCH_ACT_SELECT,   /* 点中某个候选；index 是**总下标** */
    TOUCH_ACT_PAGE_NEXT,
    TOUCH_ACT_PAGE_PREV
} touch_act_t;

typedef struct {
    touch_act_t act;
    uint8_t     index; /* 仅 SELECT 有意义 */
} touch_action_t;

/**
 * 单击。
 *
 * 只有候选条上的点击才是「选择」：照片区本轮不做动作（没有缩放/详情页），
 * 空白处点击也不该产生任何语义 —— 悄悄选中一张用户没点的图，比不响应更糟。
 */
touch_action_t touch_policy_tap(const cand_strip_t *strip, int16_t x, int16_t y);

/**
 * 滑动。
 *
 * 翻的是候选**页**，所以：
 *   - 起点在候选条上不判翻页（那里是点选区，误触会让用户翻走刚看到的候选）；
 *   - 水平位移不足 CAND_SWIPE_MIN_PX 不翻（手指抖动）；
 *   - 明显偏竖直不翻（那是照片区将来的手势，不是翻页）；
 *   - 只有一页时也不翻：发一个翻不动的动作，屏上什么都不变，用户以为卡了。
 *
 * 方向：左滑（x1 < x0）→ 下一页；右滑 → 上一页。与「内容向左走 = 看后面的」一致。
 */
touch_action_t touch_policy_swipe(const cand_strip_t *strip,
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

#ifdef __cplusplus
}
#endif
