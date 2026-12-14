#include "t.h"

#include "wifi_kbd.h"

/* T36 验收补充（相对原先 7 个抽样键）：
 *   ① 穷举 key[] 全部 50 项的语义值与命中中心；
 *   ② 任意两键矩形两两不相交（重叠 = 点到 A 却命中 B）；
 *   ③ 每键宽高 >= WIFI_KBD_MIN_PX（44px 手指目标的下限）；
 *   ④ 小屏 320×200 降级：screen_w=0 且任何坐标都不命中。
 *
 * 关于「两页切换」：wifi_kbd.h 当前 API 只有单页 50 键（末两键为 SHIFT/ESC
 * 特殊键），**没有页/切换接口**。设计稿 §4.2 的「两页共用控件、只换标签」
 * 属于 display 层职责，纯算术模块不暴露页概念。因此这里按头文件真实语义
 * 穷举单页全部键，不臆造 page API；两页切换需在 display/真机侧验收。
 *
 * 期望键表在测试里独立写一份，作为与产品代码无关的 oracle：若有人改了
 * wifi_kbd.c 的 s_keymap，这里必须同步改，避免「用实现验证实现」。 */
static const uint8_t s_expected_key[WIFI_KBD_COUNT] = {
    'a','b','c','d','e','f','g','h','i','j',
    'k','l','m','n','o','p','q','r','s','t',
    'u','v','w','x','y','z','1','2','3','4',
    '5','6','7','8','9','0','!','@','#','$',
    '%','^','&','*','-','_',WIFI_KEY_BKSP,WIFI_KEY_ENTER,
    WIFI_KEY_SHIFT,WIFI_KEY_ESC
};

int main(void)
{
    t_begin("wifi_kbd_layout");

    wifi_kbd_t kbd = wifi_kbd_layout(800, 480);
    t_eq_int(kbd.screen_w, 800, "800 width");
    t_eq_int(kbd.screen_h, 480, "480 height");
    t_true(kbd.cell_w >= WIFI_KBD_MIN_PX, "key width usable");
    t_true(kbd.cell_h >= WIFI_KBD_MIN_PX, "key height usable");

    /* 穷举全部键：存储值 == 独立期望值；命中几何中心 == 同一个期望值。
     * 用中心点而非左上角，避免把相邻键的边界判据混进来。 */
    t_begin("wifi_kbd_all_keys_hit");
    for (uint8_t i = 0; i < WIFI_KBD_COUNT; i++) {
        const wifi_kbd_key_t *k = &kbd.key[i];
        const int16_t cx = (int16_t)(k->x + k->w / 2);
        const int16_t cy = (int16_t)(k->y + k->h / 2);
        t_eq_int(k->key, s_expected_key[i], "key semantic value");
        t_eq_int(wifi_kbd_hit(&kbd, cx, cy), s_expected_key[i], "hit center key");
    }

    /* 每键触控面积下限：小于 32px 在 4.3" 上按不准（A17）。 */
    t_begin("wifi_kbd_key_size");
    for (uint8_t i = 0; i < WIFI_KBD_COUNT; i++) {
        t_true(kbd.key[i].w >= WIFI_KBD_MIN_PX, "key width >= min");
        t_true(kbd.key[i].h >= WIFI_KBD_MIN_PX, "key height >= min");
    }

    /* 两两不相交：半开区间 [x,x+w)×[y,y+h) 的相交判据，遍历全部 i<j 对。
     * 任一处重叠都会让「看到的键」与「命中的键」不是同一个。 */
    t_begin("wifi_kbd_no_overlap");
    bool no_overlap = true;
    for (uint8_t i = 0; i < WIFI_KBD_COUNT; i++) {
        for (uint8_t j = (uint8_t)(i + 1U); j < WIFI_KBD_COUNT; j++) {
            const wifi_kbd_key_t *a = &kbd.key[i];
            const wifi_kbd_key_t *b = &kbd.key[j];
            const bool overlap =
                (a->x < b->x + b->w) && (b->x < a->x + a->w) &&
                (a->y < b->y + b->h) && (b->y < a->y + a->h);
            if (overlap) {
                no_overlap = false;
            }
        }
    }
    t_true(no_overlap, "all key rects disjoint");

    t_begin("wifi_kbd_outside");
    t_eq_int(wifi_kbd_hit(&kbd, -1, -1), WIFI_KEY_NONE, "outside hit");

    t_begin("wifi_kbd_small");
    wifi_kbd_t small = wifi_kbd_layout(320, 200);
    t_eq_int(small.screen_w, 0, "small screen no layout");
    t_eq_int(wifi_kbd_hit(&small, 10, 10), WIFI_KEY_NONE, "small screen no hit");

    t_summary();
    return 0;
}
