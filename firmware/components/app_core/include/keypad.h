/**
 * keypad.h — 配对码数字键盘的几何与命中（纯逻辑）
 *
 * 为什么固件非要有键盘：后端只提供 `POST /v1/devices/claim-code`（家庭会话发码）
 * 和 `POST /v1/devices/claim`（设备用码换凭据）。也就是「小程序出码、相框输码」是
 * **唯一**的绑定路径 —— 没有输入装置就完不成 day-0 配对，后面所有接口都调不通。
 *
 * 为什么不做全键盘：码是 6 位纯数字。全键盘只增加误触面积和实现风险，
 * 文字输入的主入口固定在手机端（技术方案 §4.5）。
 *
 * 和候选条同一个理由放在 `app_core`：`app_display` 画键、`app_touch` 判命中，
 * 而 touch 只能依赖 app_core，几何必须一处算。
 *
 * 布局（800×480，等比给出，参数化只为 host 上能换尺寸断言）：
 *
 *   ┌──────────────────────────────┐
 *   │        配对相框   (28号, 2..33)│
 *   │    ▢ ▢ ▢ ▢ ▢ ▢   (38..108)  │  码格 6×80，间距 10，居中(135..665)
 *   │   请输入 6 位配对码 (110..132) │
 *   ├──────────────────────────────┤
 *   │   1      │   2      │   3    │
 *   │   4      │   5      │   6    │  每键 248×76，间距 6，左右边距 22
 *   │   7      │   8      │   9    │  键盘 140..462，底部留 16
 *   │  回退    │   0      │ (空)   │
 *   └──────────────────────────────┘
 *
 * 三个刻意的选择：
 *   - **没有确认键**：输满 6 位自动提交（`pair_flow_digit` 返回 true）。
 *     老人不会想到再按一次「确定」，两段式流程只会让人卡在第二步。
 *   - **DEL 在左下角而不是右下角**：拇指从右下起手最顺，删除键放在那儿
 *     会让「手滑」变成「白输」。
 *   - **右下留空**：宁可空一格，也不放一个没有明确后果的按键。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 非数字键的取值；数字键直接用 0x00~0x09 */
#define KP_KEY_NONE 0xFFu
#define KP_KEY_DEL  0x0Au

#define KP_COLS      3
#define KP_ROWS      4
#define KP_KEY_COUNT (KP_COLS * KP_ROWS)
#define KP_CODE_LEN  6

/** 键盘区上边界占屏高的比例（上面留给码格）。用比例而非绝对值，改分辨率不用重排 */
#define KP_TOP_NUM 140
#define KP_TOP_DEN 480

/**
 * 码格的上边与高度（同样按屏高比例）。
 *
 * 480 下 → y=38, h=70。上面 0..34 给标题（28 号字），下面 108..136 给状态文案
 * （20 号字），键盘从 140 起 —— 四段互不重叠。
 * 早先的算法是 h = top-32 = 108、y = (top-h)/2 = 16：格子成了 66×108 的竖长条，
 * 且与标题重叠 35px（真机上表现为格子里那道竖线，其实是标题笔画）。
 */#define KP_CODE_Y_NUM 38
#define KP_CODE_Y_DEN 480
#define KP_CODE_H_NUM 70
#define KP_CODE_H_DEN 480

/**
 * 键的最小边长。小于它就不布局（返回全 0）。
 * 10px 见方的数字键没人点得中 —— 画出来只会把「配对做不完」从看得见的失败
 * 变成看不见的失败。
 */
#define KP_MIN_KEY_PX 32

typedef struct {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
    uint8_t key; /* 0~9 / KP_KEY_DEL / KP_KEY_NONE（空位） */
} kp_key_t;

typedef struct {
    int16_t  screen_w;
    int16_t  screen_h;
    int16_t  top;    /* 键盘区上边界 */
    int16_t  cell_w;
    int16_t  cell_h;
    int16_t  gap;
    kp_key_t key[KP_KEY_COUNT];
} keypad_t;

/** 算出整张键盘。screen 太小时退化为全 0（不崩、不画） */
keypad_t keypad_layout(int16_t screen_w, int16_t screen_h);

/** 命中返回键值（0~9 / KP_KEY_DEL / KP_KEY_NONE），空位与键盘外都返回 KP_KEY_NONE */
uint8_t keypad_hit(const keypad_t *kp, int16_t x, int16_t y);

/** 第 i 个码格（0..5）的矩形。display 用它画 6 个格子，与命中同一套算术 */
void keypad_code_cell(const keypad_t *kp, uint8_t i, kp_key_t *out);

/** 该键值是不是可接受的一位数字 */
static inline bool keypad_is_digit(uint8_t key)
{
    return key <= 9u;
}

#ifdef __cplusplus
}
#endif
