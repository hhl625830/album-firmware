/**
 * app_key.h — 4 个 ADC 物理键的手势映射（V1.3 T04 / A08，纯逻辑，host 可断言）
 *
 * 板卡上 VOL± / MODE / SET 已在 BSP 配置，业务此前未占用；本模块不新增硬件 BOM。
 * 只做「按下/抬起 + 单调毫秒 → 键 + 手势 → 值事件」，不读 ADC、不读时钟、不分配。
 * ADC 电压采样归一由 BSP/触摸层负责，调 app_key_feed() 送入即可。
 *
 * 手势语义（拍板 17 / 18，唯一口径）：
 *   SET   短按  → EV_UI_SHOW_QR（屏显绑定二维码；ui_model 回读 app_state.qr_payload）
 *   SET   长按  → EV_UI_UNBIND_HOLD(1) → 3s 时 EV_UI_UNBIND_ASK；松手取消只发
 *                EV_UI_UNBIND_HOLD(0)，**不发 EV_UI_UNBIND_CHOICE、一条数据都不清**
 *   MODE  长按  → EV_KEY_ACTION(MODE, LONG)，app_net 清 Wi-Fi 并重进配网
 *   MODE  短按  → EV_KEY_ACTION(MODE, SHORT)
 *   VOL±  短按  → EV_KEY_ACTION(VOL_*, SHORT)，app_audio 调 audio_set_volume()
 *
 * 二次确认链完全复用 EV_UI_UNBIND_*，本模块不新增解绑语义；不可撤销动作只在
 * 用户在弹窗上确认（EV_UI_UNBIND_CHOICE(1)）后由既有订阅者执行。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"
#include "app_event.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_KEY_SHORT_MAX_MS   1000U   /**< ≤1s 算短按；真机自然按键约 0.9s，300ms 过于苛刻 */
#define APP_KEY_HOLD_HINT_MS   1200U   /**< 按住 1.2s 出「继续按住」横条 */
#define APP_KEY_LONG_MS        3000U   /**< 长按 3s 触发不可撤销动作的「请求」 */
#define APP_KEY_VOL_STEP_PCT   10U     /**< 音量步进百分比（app_audio 消费） */

typedef enum {
    APP_KEY_GESTURE_NONE = 0,
    APP_KEY_GESTURE_SHORT,
    APP_KEY_GESTURE_LONG
} app_key_gesture_t;

/** 事件出口。host 单测注入捕获函数；设备侧由 app_core.c 接到 app_event_post。 */
typedef app_err_t (*app_key_sink_t)(const app_event_t *ev, void *ctx);

typedef struct {
    app_key_id_t      id;          /**< 固定的键 ID（初始化时填） */
    bool              down;        /**< 当前是否按住 */
    bool              hint_sent;   /**< 长按进度横条是否已发 */
    bool              long_fired;  /**< 3s 长按是否已发（防重复触发） */
    uint32_t          down_ms;     /**< 按下时刻（单调毫秒） */
} app_key_one_t;

typedef struct {
    app_key_one_t   key[APP_KEY_ID_MAX];
    app_key_sink_t  sink;
    void           *ctx;
} app_key_states_t;

/** BSP 按键标签 → 键 ID。未知标签返回 APP_KEY_ID_MAX（调用方直接忽略）。 */
app_key_id_t app_key_from_label(const char *label);

/** 初始化：把每个槽的 id 填好、状态清零，设置事件出口。sink 为空则只记状态不发事件。 */
void app_key_init(app_key_states_t *st, app_key_sink_t sink, void *ctx);

/**
 * 喂入一次电平变化。
 * @param st    状态块
 * @param key   哪个键
 * @param down  true=按下，false=抬起
 * @param now_ms 单调毫秒（由调用方注入，本模块不读时钟）
 *
 * 松手时：若该键是 SET 且曾发过长按进度，必发 EV_UI_UNBIND_HOLD(0) 收起横条；
 * 未到 3s 的取消**绝不**发 EV_UI_UNBIND_CHOICE(1)，因此不触发任何清数据路径。
 */
void app_key_feed(app_key_states_t *st, app_key_id_t key, bool down, uint32_t now_ms);

/** 长按进度节拍：按住超过 1.2s 发 HOLD(1)，超过 3s 发对应动作；返回是否发了事件。 */
bool app_key_tick(app_key_states_t *st, uint32_t now_ms);

/** 当前是否处于 SET 长按确认流程（供渲染层/测试查询） */
bool app_key_unbind_pending(const app_key_states_t *st);

#ifdef __cplusplus
}
#endif
