#ifndef NIGHT_POLICY_H
#define NIGHT_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 暗阈值 10 lux 持续 30s；亮阈值 30 lux 持续 5s。
 * 夜间唤醒后 5 分钟给低亮而不是直接熄屏，避免突然全亮刺眼。 */
#define NIGHT_DARK_LUX         10.0f
#define NIGHT_BRIGHT_LUX       30.0f
#define NIGHT_DARK_HOLD_MS     30000U
#define NIGHT_BRIGHT_HOLD_MS   5000U
#define NIGHT_WAKE_HOLD_MS     (5U * 60U * 1000U)
#define NIGHT_DIM_PCT          25U
#define NIGHT_FULL_PCT        100U

typedef enum {
    NIGHT_LUX_UNKNOWN = 0,
    NIGHT_LUX_DARK,
    NIGHT_LUX_BRIGHT,
} night_lux_state_t;

typedef struct {
    night_lux_state_t state;
    uint32_t started_ms;
    bool pending;
} night_policy_t;

typedef struct {
    uint32_t now_ms;        /* 单调毫秒，来自 app_core_uptime_ms */
    float lux;              /* 照度；<0 表示本轮无有效读数 */
    uint8_t hour;           /* 本地小时 0-23，仅 time_valid 时有意义 */
    bool time_valid;
    uint32_t last_wake_ms;  /* 最近一次触摸/按键的单调毫秒 */
    bool wake_valid;
    bool busy;              /* 配网/OTA/配对/新照提示：禁止自动熄屏 */
} night_input_t;

typedef struct {
    bool night;             /* 夜判结果（时间基线 + 光感修正） */
    uint8_t backlight_pct;  /* 0=熄屏，25=低亮，100=全亮 */
    bool led_off;           /* 辅助灯在夜间关闭 */
} night_output_t;

void night_policy_init(night_policy_t *p);

/* 纯逻辑：不读时钟、不读传感器、不分配。所有输入由调用方注入。 */
night_output_t night_policy_update(night_policy_t *p, const night_input_t *in);

/* 本地时间窗 22:00-06:00。 */
bool night_policy_in_window(uint8_t hour);

#ifdef __cplusplus
}
#endif

#endif
