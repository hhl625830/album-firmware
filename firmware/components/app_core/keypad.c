/**
 * keypad.c — 键盘几何实现
 *
 * 全是算术：不读屏幕、不查表、不分配。屏幕尺寸由调用方传入。
 */
#include "keypad.h"

#include <string.h>

/* 边距与间距按 800 宽设计：22 + 248 + 6 + 248 + 6 + 248 + 22 = 800
 * 换分辨率时按比例缩，但 800 下是整除的（不留 0.5px 的缝） */
#define KP_MARGIN_X 22

/* 底部边距 16：原来只留 6px，第四行键的下边缘几乎贴着屏框 —— 左右各有 22px
 * 边距、下方只有 6px，肉眼读成「键盘滑出了屏幕」。真机照片上就是这样。
 * 代价是键高 79 → 76，仍然远大于 KP_MIN_KEY_PX。 */
#define KP_MARGIN_BOTTOM 16

/* 键位表：行优先。KP_KEY_NONE 是空位（宁可空着也不放后果不明的键） */
static const uint8_t s_keymap[KP_KEY_COUNT] = {
    1, 2, 3,
    4, 5, 6,
    7, 8, 9,
    KP_KEY_DEL, 0, KP_KEY_NONE,
};

keypad_t keypad_layout(int16_t screen_w, int16_t screen_h)
{
    keypad_t kp;
    memset(&kp, 0, sizeof(kp));

    if (screen_w <= 0 || screen_h <= 0) {
        return kp;
    }
    kp.screen_w = screen_w;
    kp.screen_h = screen_h;

    /* 边距按宽度等比缩放，保证小屏上还有边距 */
    const int16_t margin_x = (int16_t)((int32_t)KP_MARGIN_X * screen_w / 800);
    const int16_t gap = (int16_t)((int32_t)6 * screen_w / 800);
    kp.gap = gap;

    const int16_t top = (int16_t)((int32_t)screen_h * KP_TOP_NUM / KP_TOP_DEN);
    kp.top = top;

    const int16_t usable_w = (int16_t)(screen_w - 2 * margin_x - (KP_COLS - 1) * gap);
    const int16_t usable_h = (int16_t)(screen_h - top - KP_MARGIN_BOTTOM - (KP_ROWS - 1) * gap);
    if (usable_w <= 0 || usable_h <= 0) {
        return kp; /* 屏太小：全 0，调用方按"没有键盘"处理，别画出负尺寸的键 */
    }

    kp.cell_w = (int16_t)(usable_w / KP_COLS);
    kp.cell_h = (int16_t)(usable_h / KP_ROWS);

    /* 键太小就别画了：10px 见方的数字键，老人根本点不中，画出来只是把
     * "配对做不完"从"看得见的失败"变成"看不见的失败"。宁可返回空布局，
     * 让上层按"这台设备没有键盘"处理（走手机端绑定）。 */
    if (kp.cell_w < KP_MIN_KEY_PX || kp.cell_h < KP_MIN_KEY_PX) {
        memset(&kp, 0, sizeof(kp));
        return kp;
    }

    for (uint8_t r = 0; r < KP_ROWS; r++) {
        for (uint8_t c = 0; c < KP_COLS; c++) {
            const uint8_t i = (uint8_t)(r * KP_COLS + c);
            kp_key_t *k = &kp.key[i];
            k->x = (int16_t)(margin_x + c * (kp.cell_w + gap));
            k->y = (int16_t)(top + r * (kp.cell_h + gap));
            k->w = kp.cell_w;
            k->h = kp.cell_h;
            k->key = s_keymap[i];
        }
    }
    return kp;
}

uint8_t keypad_hit(const keypad_t *kp, int16_t x, int16_t y)
{
    if (kp == NULL || kp->cell_w <= 0 || kp->cell_h <= 0) {
        return KP_KEY_NONE;
    }
    for (uint8_t i = 0; i < KP_KEY_COUNT; i++) {
        const kp_key_t *k = &kp->key[i];
        if (k->key == KP_KEY_NONE) {
            continue; /* 空位：即使坐标落在上面也不响应，避免"点了没反应"被当成卡死 */
        }
        /* 半开区间：恰好落在两键之间的缝上判未命中，比"算给左边那颗"更不容易误触 */
        if (x >= k->x && x < (int16_t)(k->x + k->w) &&
            y >= k->y && y < (int16_t)(k->y + k->h)) {
            return k->key;
        }
    }
    return KP_KEY_NONE;
}

void keypad_code_cell(const keypad_t *kp, uint8_t i, kp_key_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->key = KP_KEY_NONE;
    if (kp == NULL || i >= KP_CODE_LEN || kp->screen_w <= 0) {
        return;
    }

    /* 6 格等宽居中，格宽取屏宽的 1/10（800 → 80），间距 1/8 格宽（10）。
     *
     * 原来取 1/12（66），6 格总宽只有 436，而下方键盘占 756 —— 真机上看是
     * 「6 个格子缩在中间、键盘铺满整行」，重心对不上，格子也显小。
     * 现在总宽 530（135..665），既有存在感又不至于宽成扁条（80×70 近乎正方）。 */
    const int16_t w = (int16_t)(kp->screen_w / 10);
    const int16_t gap = (int16_t)(w / 8);
    const int16_t total = (int16_t)(KP_CODE_LEN * w + (KP_CODE_LEN - 1) * gap);
    const int16_t x0 = (int16_t)((kp->screen_w - total) / 2);

    /* 格子位置与高度按屏高等比给（480 → y=38, h=70）。
     *
     * 原来算的是 h = top-32 = 108、y = (top-h)/2 = 16，格子是 66×108 的竖长条，
     * 而且 y=16..124 与标题（28 号字，y=20..51）**重叠 35px** —— 真机上表现为
     * 格子里浮着一道竖线（其实是标题笔画）。同时 108 高对 48 号数字太空。
     * 现在：标题 2..33、码格 38..108、提示文案 112..134、键盘 140 起，四段不重叠。 */
    const int16_t y = (int16_t)((int32_t)kp->screen_h * KP_CODE_Y_NUM / KP_CODE_Y_DEN);
    const int16_t h = (int16_t)((int32_t)kp->screen_h * KP_CODE_H_NUM / KP_CODE_H_DEN);

    out->x = (int16_t)(x0 + i * (w + gap));
    out->y = y;
    out->w = w;
    out->h = (h > 0) ? h : 0;
}
