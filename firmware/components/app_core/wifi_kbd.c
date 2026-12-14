#include "wifi_kbd.h"

#include <string.h>

static const uint8_t s_keymap[WIFI_KBD_COUNT] = {
    'a','b','c','d','e','f','g','h','i','j',
    'k','l','m','n','o','p','q','r','s','t',
    'u','v','w','x','y','z','1','2','3','4',
    '5','6','7','8','9','0','!','@','#','$',
    '%','^','&','*','-','_',WIFI_KEY_BKSP,WIFI_KEY_ENTER,
    WIFI_KEY_SHIFT,WIFI_KEY_ESC
};

wifi_kbd_t wifi_kbd_layout(int16_t screen_w, int16_t screen_h)
{
    wifi_kbd_t kbd;
    memset(&kbd, 0, sizeof(kbd));
    if (screen_w <= 0 || screen_h <= 0) {
        return kbd;
    }

    kbd.screen_w = screen_w;
    kbd.screen_h = screen_h;
    kbd.top = (int16_t)((int32_t)screen_h * 248 / 480);
    kbd.gap = (int16_t)((int32_t)6 * screen_w / 800);
    const int16_t margin = (int16_t)((int32_t)12 * screen_w / 800);
    const int16_t bottom = (int16_t)((int32_t)12 * screen_h / 480);
    const int16_t usable_w = screen_w - 2 * margin - (WIFI_KBD_COLS - 1) * kbd.gap;
    const int16_t usable_h = screen_h - kbd.top - bottom - (WIFI_KBD_ROWS - 1) * kbd.gap;
    if (usable_w <= 0 || usable_h <= 0) {
        return kbd;
    }
    kbd.cell_w = usable_w / WIFI_KBD_COLS;
    kbd.cell_h = usable_h / WIFI_KBD_ROWS;
    if (kbd.cell_w < WIFI_KBD_MIN_PX || kbd.cell_h < WIFI_KBD_MIN_PX) {
        memset(&kbd, 0, sizeof(kbd));
        return kbd;
    }

    for (uint8_t r = 0; r < WIFI_KBD_ROWS; r++) {
        for (uint8_t c = 0; c < WIFI_KBD_COLS; c++) {
            const uint8_t i = (uint8_t)(r * WIFI_KBD_COLS + c);
            kbd.key[i].x = (int16_t)(margin + c * (kbd.cell_w + kbd.gap));
            kbd.key[i].y = (int16_t)(kbd.top + r * (kbd.cell_h + kbd.gap));
            kbd.key[i].w = kbd.cell_w;
            kbd.key[i].h = kbd.cell_h;
            kbd.key[i].key = s_keymap[i];
        }
    }
    return kbd;
}

uint8_t wifi_kbd_hit(const wifi_kbd_t *kbd, int16_t x, int16_t y)
{
    if (kbd == NULL || kbd->cell_w <= 0 || kbd->cell_h <= 0) {
        return WIFI_KEY_NONE;
    }
    for (uint8_t i = 0; i < WIFI_KBD_COUNT; i++) {
        const wifi_kbd_key_t *k = &kbd->key[i];
        if (x >= k->x && x < (int16_t)(k->x + k->w) &&
            y >= k->y && y < (int16_t)(k->y + k->h)) {
            return k->key;
        }
    }
    return WIFI_KEY_NONE;
}

bool wifi_kbd_is_printable(uint8_t key)
{
    return key >= 0x21u && key <= 0x7Eu;
}

uint8_t wifi_reason_to_result(uint32_t reason)
{
    if (reason == 15U || reason == 204U || reason == 2U || reason == 4U) {
        return 1U;
    }
    return 2U;
}
