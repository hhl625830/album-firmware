/**
 * t_keypad.c — 配对键盘几何与命中的 host 断言
 *
 * 键盘错了的后果是"配对永远做不完"：少一个数字键，含该数字的码就输不进去；
 * 键位重叠，点 5 出 6；码格与键盘重叠，点了没反应 —— 而且这些都发生在拆箱第一天，
 * 用户没有任何耐心去排查。所以在没有屏幕的时候就要把它算清楚。
 */
#include "keypad.h"

#include <string.h>

#include "t.h"

int main(void)
{
    t_begin("keypad");

    const keypad_t kp = keypad_layout(800, 480);

    /* ================= 1. 几何 ================= */
    {
        t_eq_int(kp.screen_w, 800, "屏宽");
        t_eq_int(kp.top, 140, "键盘区上边界 = 480*140/480");
        t_eq_int(kp.gap, 6, "间距");
        t_eq_int(kp.cell_w, 248, "键宽 = (800-44-12)/3，整除");
        t_eq_int(kp.cell_h, 79, "键高 = (480-140-6-18)/4");

        /* 22 + 248 + 6 + 248 + 6 + 248 + 22 = 800：右边不多不少 */
        const kp_key_t *last = &kp.key[KP_KEY_COUNT - 1];
        t_eq_int(last->x + last->w, 778, "最右键右边界 778");
        t_eq_int(kp.screen_w - (last->x + last->w), 22, "右边距与左边距一致");

        /* 最后一行底边不能超出屏幕 */
        const int16_t bottom = (int16_t)(kp.key[KP_KEY_COUNT - 1].y + kp.key[KP_KEY_COUNT - 1].h);
        t_eq_int(bottom, 474, "最下一行底边 474");
        t_true(bottom <= kp.screen_h, "不超出屏幕");

        /* 键盘区不得压到码格区 */
        t_true(kp.key[0].y >= kp.top, "第一行从 top 开始");
    }

    /* ================= 2. 键位表：0~9 齐全且不重复 ================= */
    {
        uint8_t seen[11] = {0}; /* 0..9 + DEL */
        for (uint8_t i = 0; i < KP_KEY_COUNT; i++) {
            const uint8_t k = kp.key[i].key;
            if (k == KP_KEY_NONE) {
                continue;
            }
            t_true(k <= KP_KEY_DEL, "键值在合法范围");
            seen[k]++;
        }
        for (uint8_t d = 0; d <= 9; d++) {
            /* 少一个数字键 = 含该数字的码永远输不进去，配对做不完 */
            t_eq_int(seen[d], 1, "每个数字键恰好一个");
        }
        t_eq_int(seen[KP_KEY_DEL], 1, "删除键恰好一个");
        t_eq_int(kp.key[9].key, KP_KEY_DEL, "DEL 在左下角（行 3 第 1 列）");
        t_eq_int(kp.key[10].key, 0, "0 在 DEL 右边");
        t_eq_int(kp.key[11].key, KP_KEY_NONE, "右下留空");
    }

    /* ================= 3. 命中：键心 ================= */
    {
        /* 行 0 三颗：y 140..219，键心 y=179 */
        t_eq_int(keypad_hit(&kp, 146, 179), 1, "键心 → 1");
        t_eq_int(keypad_hit(&kp, 400, 179), 2, "键心 → 2");
        t_eq_int(keypad_hit(&kp, 654, 179), 3, "键心 → 3");

        /* 行 3：DEL / 0 / 空 */
        t_eq_int(keypad_hit(&kp, 146, 434), KP_KEY_DEL, "左下 → DEL");
        t_eq_int(keypad_hit(&kp, 400, 434), 0, "中下 → 0");
        t_eq_int(keypad_hit(&kp, 654, 434), KP_KEY_NONE, "右下空位不响应");
    }

    /* ================= 4. 命中：边界与缝隙 ================= */
    {
        /* 半开区间 [x, x+w)：左上角算命中，右下角算下一格 */
        t_eq_int(keypad_hit(&kp, 22, 140), 1, "左上角命中 1");
        t_eq_int(keypad_hit(&kp, 21, 140), KP_KEY_NONE, "左边界外 1px 不命中");
        t_eq_int(keypad_hit(&kp, 270, 179), KP_KEY_NONE, "键右边界（270）落在缝隙里");
        t_eq_int(keypad_hit(&kp, 276, 179), 2, "缝隙右侧 1px 命中 2");

        t_eq_int(keypad_hit(&kp, 146, 139), KP_KEY_NONE, "键盘区上方不命中");
        t_eq_int(keypad_hit(&kp, 146, 474), KP_KEY_NONE, "最下一行下方不命中");
        t_eq_int(keypad_hit(&kp, -1, 179), KP_KEY_NONE, "负坐标不命中");
        t_eq_int(keypad_hit(&kp, 900, 179), KP_KEY_NONE, "超出屏宽不命中");
    }

    /* ================= 5. 码格：6 个，居中，不与键盘重叠 ================= */
    {
        kp_key_t c0, c5;
        keypad_code_cell(&kp, 0, &c0);
        keypad_code_cell(&kp, 5, &c5);

        t_eq_int(c0.w, 66, "格宽 = 800/12");
        t_eq_int(c5.x + c5.w, kp.screen_w - c0.x, "左右对称（居中）");
        t_true(c0.y + c0.h <= kp.top, "码格不压键盘");
        t_true(c0.y >= 0, "码格不超出屏幕上边");

        /* 第 i 格逐个右移，不重叠 */
        for (uint8_t i = 1; i < KP_CODE_LEN; i++) {
            kp_key_t a, b;
            keypad_code_cell(&kp, (uint8_t)(i - 1), &a);
            keypad_code_cell(&kp, i, &b);
            t_true(b.x > a.x + a.w, "相邻码格有间距");
        }

        /* 越界索引不写坏内存，输出被清零 */
        kp_key_t bad;
        memset(&bad, 0x5A, sizeof(bad));
        keypad_code_cell(&kp, 9, &bad);
        t_eq_int(bad.w, 0, "越界索引输出 0 尺寸");
        keypad_code_cell(&kp, 0, NULL);
        t_true(1, "NULL 输出不崩");
    }

    /* ================= 6. 退化输入不崩 ================= */
    {
        const keypad_t z = keypad_layout(0, 0);
        t_eq_int(z.cell_w, 0, "0 尺寸无键宽");
        t_eq_int(keypad_hit(&z, 100, 100), KP_KEY_NONE, "退化键盘不命中");

        const keypad_t tiny = keypad_layout(30, 20);
        t_eq_int(keypad_hit(&tiny, 5, 5), KP_KEY_NONE, "屏太小不画键也不崩");
        t_eq_int(tiny.cell_w, 0, "屏太小键宽为 0");

        t_eq_int(keypad_hit(NULL, 100, 100), KP_KEY_NONE, "NULL 键盘不崩");
    }

    /* ================= 7. 别的分辨率：等比缩小仍可用 ================= */
    {
        const keypad_t hd = keypad_layout(480, 320);
        t_true(hd.cell_w > 0 && hd.cell_h > 0, "480×320 仍能布局");
        t_true(hd.top > 0 && hd.top < 320, "top 在屏内");
        /* 键心必定命中自己 */
        const kp_key_t *k = &hd.key[4]; /* 数字 5 */
        const uint8_t hit = keypad_hit(&hd, (int16_t)(k->x + k->w / 2), (int16_t)(k->y + k->h / 2));
        t_eq_int(hit, 5, "换分辨率后键心仍命中自身");
    }

    /* ================= 8. 键值语义 ================= */
    {
        t_true(keypad_is_digit(0), "0 是数字");
        t_true(keypad_is_digit(9), "9 是数字");
        t_true(!keypad_is_digit(KP_KEY_DEL), "DEL 不是数字");
        t_true(!keypad_is_digit(KP_KEY_NONE), "NONE 不是数字");
    }

    return t_summary();
}
