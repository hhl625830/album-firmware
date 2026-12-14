#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_KBD_COLS 10
#define WIFI_KBD_ROWS 5
#define WIFI_KBD_COUNT (WIFI_KBD_COLS * WIFI_KBD_ROWS)
#define WIFI_KBD_MIN_PX 32

#define WIFI_KEY_NONE 0xFFu
#define WIFI_KEY_BKSP 0x08u
#define WIFI_KEY_ENTER 0x0Au
#define WIFI_KEY_ESC 0x1Bu
#define WIFI_KEY_SHIFT 0x7Fu

typedef struct {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
    uint8_t key;
} wifi_kbd_key_t;

typedef struct {
    int16_t screen_w;
    int16_t screen_h;
    int16_t top;
    int16_t cell_w;
    int16_t cell_h;
    int16_t gap;
    wifi_kbd_key_t key[WIFI_KBD_COUNT];
} wifi_kbd_t;

wifi_kbd_t wifi_kbd_layout(int16_t screen_w, int16_t screen_h);
uint8_t wifi_kbd_hit(const wifi_kbd_t *kbd, int16_t x, int16_t y);
bool wifi_kbd_is_printable(uint8_t key);
uint8_t wifi_reason_to_result(uint32_t reason);

#ifdef __cplusplus
}
#endif
