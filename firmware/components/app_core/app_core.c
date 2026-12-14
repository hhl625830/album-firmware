/**
 * app_core.c — 内核装配与运行态快照（开发文档 §1.2 / §2.2 / §2.5）
 */
#include "app_core.h"
#include "app_key.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app_core";

/** 4 个物理键的手势 → 既有/新增值事件。app_key 本身是纯逻辑（host 可断言），
 *  事件出口在这里接：app_core 是唯一同时认识 app_event 与 app_key 的装配点。 */
static app_key_states_t s_keys;
static esp_timer_handle_t s_key_tick;

static app_err_t key_event_sink(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    return app_event_post(ev);
}

/** 是否有键仍按住。抬起事件可能丢，节拍据此自行收尾。 */
static bool any_key_down(void)
{
    for (uint8_t i = 0; i < (uint8_t)APP_KEY_ID_MAX; i++) {
        if (s_keys.key[i].down) {
            return true;
        }
    }
    return false;
}

/**
 * 长按进度节拍。**只在按键按住期间运行**，松开即停。
 *
 * 不能做成常驻 50ms 周期定时器：真机实测它会在 WiFi 初始化/Flash 操作期间
 * 触发 cache 异常并重启。按键是低频本地动作，按住时才开节拍既避开该窗口，
 * 也不在空闲时白白唤醒 CPU。
 */
static void key_tick_cb(void *arg)
{
    (void)arg;
    (void)app_key_tick(&s_keys, (uint32_t)(esp_timer_get_time() / 1000));
    if (s_key_tick != NULL && !any_key_down()) {
        (void)esp_timer_stop(s_key_tick);
    }
}

/* 快照用临界区保护：只做定长值拷贝，不借出内部指针（§2.1 禁止全局可变结构体 + 大锁） */
static app_state_t   s_state;
static portMUX_TYPE  s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static bool          s_core_ready;
static uint32_t      s_last_input_ms; /* 0 = 开机后尚无用户输入 */

static const char *reset_reason_str(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:  return "poweron";
    case ESP_RST_EXT:      return "ext";
    case ESP_RST_SW:       return "sw";
    case ESP_RST_PANIC:    return "panic";
    case ESP_RST_INT_WDT:  return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT:      return "wdt";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP:return "deepsleep";
    case ESP_RST_SDIO:     return "sdio";
    default:               return "unknown";
    }
}

const char *app_core_reset_reason(void)
{
    /* 唯一字符串映射留在 app_core：装配层（boot 行）与 core_ready 共用同一口径，
     * 不把 esp_reset_reason_t 泄进 app_core.h 的纯契约。 */
    return reset_reason_str(esp_reset_reason());
}

app_err_t app_core_init(void)
{
    memset(&s_state, 0, sizeof(s_state));

    /* 夜间策略用本地小时。TZ 在这里一次设好，业务组件只读 libc，
     * 不再各自依赖 app_net 拿墙上时间（分层门禁禁止 display → net）。 */
    (void)setenv("TZ", "CST-8", 1);
    tzset();
    s_last_input_ms = 0;

    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc != NULL && desc->version[0] != '\0') {
        /* 逐字节截断到 fw_version 容量，避免 format-truncation 告警与超长版本号 */
        const size_t cap = sizeof(s_state.fw_version) - 1;
        size_t n = 0;
        while (n < cap && desc->version[n] != '\0') {
            n++;
        }
        memcpy(s_state.fw_version, desc->version, n);
        s_state.fw_version[n] = '\0';
    } else {
        snprintf(s_state.fw_version, sizeof(s_state.fw_version), "%s", "dev");
    }
    snprintf(s_state.reset_reason, sizeof(s_state.reset_reason), "%s",
             reset_reason_str(esp_reset_reason()));

    s_state.scene = SCENE_BOOT;

    /* 任务表先行自检：核/优先级/栈是架构约束，装歪了宁可不启动也不要带病运行 */
    if (app_task_check_table() != APP_OK) {
        return APP_ERR_INVALID_STATE;
    }

    /* 句柄池失败只降级（通道二不可用），不阻断启动 */
    (void)app_ref_pool_init();

    /* 320KiB 录音缓冲：开机一次取好，运行期零分配（app_buf.h）。
     * 失败只降级为「语音入口不可用」，屏上走 mic_fault 横条 —— 不阻断启动，
     * 因为照片 / 命令 / OTA 这条主链与麦克风无关，让它们陪葬没有道理。 */
    if (app_buf_init() != APP_OK) {
        APP_LOGW(TAG, "buf_degraded", "degrade=no_voice_input reason=no_mem");
    }

    const app_err_t err = app_event_platform_init();
    if (err != APP_OK) {
        return err;
    }
    app_key_init(&s_keys, key_event_sink, NULL);

    /* app_key 的 1.2s / 3s 长按判定靠节拍推进；没有定时器则短按仍可用、
     * SET/MODE 长按永远不会触发。只创建不启动：第一次按下才起 50ms 节拍，
     * 松开即停（见 key_tick_cb 注释）。创建失败只降级，不阻断启动。 */
    const esp_timer_create_args_t tick_args = {
        .callback = key_tick_cb,
        .name = "key_tick",
    };
    if (esp_timer_create(&tick_args, &s_key_tick) != ESP_OK) {
        s_key_tick = NULL;
        APP_LOGW(TAG, "key_timer_create_fail", "degrade=no_long_press");
    }

    /* 候选表跟着内核一起就位：它是 display / touch / photo 三方共读的会话态，
     * 晚于任何消费者初始化都会让首轮检索落在空表上。失败只降级（大不了没有候选条），
     * 不阻断启动 —— 相框还能展示命令下发的照片。 */
    if (app_cand_init() != APP_OK) {
        APP_LOGW(TAG, "cand_init_fail", "degrade=no_candidate_strip");
    }

    s_core_ready = true;

    APP_LOGI(TAG, "core_ready", "fw=%s reset=%s", s_state.fw_version, s_state.reset_reason);
    return APP_OK;
}

app_err_t app_core_start(void)
{
    if (!s_core_ready) {
        return APP_ERR_INVALID_STATE;
    }
    const app_err_t err = app_event_platform_start();
    if (err != APP_OK) {
        return err;
    }
    APP_LOGI(TAG, "core_started", "queue_len=%" PRIu32, app_event_queue_depth());
    return APP_OK;
}

uint32_t app_core_uptime_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

bool app_core_local_hour(uint8_t *hour)
{
    if (hour == NULL) {
        return false;
    }
    const time_t now = time(NULL);
    if (now == (time_t)-1) {
        return false;
    }
    struct tm local;
    if (localtime_r(&now, &local) == NULL || local.tm_year + 1900 < 2024) {
        return false; /* SNTP 尚未同步，墙上时间不可用 */
    }
    *hour = (uint8_t)local.tm_hour;
    return true;
}

void app_core_key_feed(app_key_id_t id, bool down)
{
    if (!s_core_ready || id < 0 || id >= APP_KEY_ID_MAX) {
        return;
    }
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    app_key_feed(&s_keys, id, down, now);
    /* 立刻推进一次：短按在抬起这一帧就出事件，不等下一拍 50ms 定时器。 */
    (void)app_key_tick(&s_keys, now);

    if (s_key_tick != NULL) {
        if (down) {
            (void)esp_timer_stop(s_key_tick);
            if (esp_timer_start_periodic(s_key_tick, 50 * 1000) != ESP_OK) {
                APP_LOGW(TAG, "key_tick_fail", "degrade=no_long_press");
            }
        } else if (!any_key_down()) {
            (void)esp_timer_stop(s_key_tick);
        }
    }
    if (down) {
        app_core_note_user_input();
    }
}

void app_core_note_user_input(void)
{
    s_last_input_ms = app_core_uptime_ms();
}

uint32_t app_core_last_input_ms(void)
{
    return s_last_input_ms;
}

app_err_t app_state_get(app_state_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_state_lock);
    *out = s_state;
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set(const app_state_t *in)
{
    if (in == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_state_lock);
    s_state = *in;
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set_scene(app_scene_id_t scene)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_state.scene = (uint8_t)scene;
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

void app_state_counter_inc(app_state_counter_t counter)
{
    app_state_counter_add(counter, 1U);
}

void app_state_counter_add(app_state_counter_t counter, uint32_t delta)
{
    if ((int)counter < 0 || counter >= STATE_COUNTER_MAX) {
        return;
    }
    taskENTER_CRITICAL(&s_state_lock);
    const uint32_t cur = s_state.counter[counter];
    const uint32_t sum = cur + delta;
    /* 饱和而不是回绕：回绕会让「平均 ASR 耗时」突然接近 0，
     * 读的人会以为性能变好了 —— 那是最糟的一种错数据 */
    s_state.counter[counter] = (sum < cur) ? 0xFFFFFFFFU : sum;
    taskEXIT_CRITICAL(&s_state_lock);
}

app_err_t app_state_set_muted(bool muted)
{
    /* 与其它字段同一把锁：读者（disp_policy）每帧整块 get，
     * 这里若绕过锁写，最多只会出现一帧角标滞后 —— 但「四者同源」的断言会随机失败，
     * 那种偶发不应归类为「硬件问题」 */
    taskENTER_CRITICAL(&s_state_lock);
    s_state.muted = muted;
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set_mic_fault(bool fault)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_state.mic_fault = fault;
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set_storage(bool sd_ok, uint16_t count, uint32_t bytes, uint32_t free_bytes)
{
    /* 这四个字段的写者只有 app_storage（挂载与每次淘汰之后），
     * 一次性写而不是 get-modify-set：中间态（例如 sd_ok=true 但 count 还是 0）
     * 会被遥测和 UI 看到，看起来就像刚丢了一批缓存 */
    taskENTER_CRITICAL(&s_state_lock);
    s_state.sd_ok = sd_ok;
    s_state.cache_count = count;
    s_state.cache_bytes = bytes;
    s_state.sd_free_bytes = free_bytes;
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set_qr_payload(const char *payload)
{
    size_t n = 0;
    if (payload != NULL) {
        while (n < (sizeof(s_state.qr_payload) - 1U) && payload[n] != '\0') {
            n++;
        }
    }
    taskENTER_CRITICAL(&s_state_lock);
    memcpy(s_state.qr_payload, (payload != NULL) ? payload : "", n);
    s_state.qr_payload[n] = '\0';
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set_bind_nonce(const char *nonce)
{
    size_t n = 0;
    if (nonce != NULL) {
        while (n < (sizeof(s_state.bind_nonce) - 1U) && nonce[n] != '\0') {
            n++;
        }
    }
    taskENTER_CRITICAL(&s_state_lock);
    memcpy(s_state.bind_nonce, (nonce != NULL) ? nonce : "", n);
    s_state.bind_nonce[n] = '\0';
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set_paired(bool paired)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_state.paired = paired;
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}

app_err_t app_state_set_current_asset(const char *asset_id)
{
    if (asset_id == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    /* 逐字节截断而不是 strncpy：asset_id 是 uuid，超长说明上游坏了，
     * 截断只影响日志可读性，不能因为一个异常字段就让展示停下来 */
    size_t n = 0;
    while (n < (sizeof(s_state.cur_asset_id) - 1U) && asset_id[n] != '\0') {
        n++;
    }

    taskENTER_CRITICAL(&s_state_lock);
    memcpy(s_state.cur_asset_id, asset_id, n);
    s_state.cur_asset_id[n] = '\0';
    s_state.cur_asset_revision++;
    if (s_state.cur_asset_revision == 0U) {
        s_state.cur_asset_revision++;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return APP_OK;
}
