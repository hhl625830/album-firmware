/**
 * app_event.c — 事件队列与订阅分发（开发文档 §2.2）
 */
#include "app_event.h"
#include "app_log.h"
#include "app_state.h"
#include "app_task.h"

#include <inttypes.h>
#include <string.h>

#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "app_core";

#define APP_EVENT_QUEUE_LEN      32
/* 上限按「事件 × 域」增长，不是按域数：ui_model 一域就订阅 20 个事件，
 * cand 4 个。按 24 估会刚好用满，后订阅的 photo / ota / pair 静默失败（真机首启实测） */
#define APP_EVENT_MAX_HANDLERS   64
#define APP_EVENT_DROP_LOG_EVERY 64
/* 分发任务等队列集的上限：既是喂狗节拍，也是「空闲时多久醒一次」的开销上限 */
#define APP_EVENT_WDT_POLL_MS    1000

typedef struct {
    app_event_id_t      id;
    app_event_handler_t fn;
    void               *ctx;
} handler_slot_t;

static QueueHandle_t s_queue;   /* 控制面：值事件，满即丢 */
static QueueHandle_t s_refq;    /* 数据面：句柄事件，满即 BUSY */
static QueueSetHandle_t s_set;
static handler_slot_t s_handlers[APP_EVENT_MAX_HANDLERS];
static size_t         s_handler_count;
static bool           s_started;
static uint32_t       s_dropped;
static uint32_t       s_ref_dropped;
static uint16_t       s_seq;

/* 只有这两类事件的丢失会直接让人看见后果，才配独占队列 */
static bool event_carries_ref(app_event_id_t id)
{
    return (id == EV_VOICE_ASR_TEXT || id == EV_SEARCH_RESULT ||
            id == EV_WIFI_SCAN_RESULT);
}

static void dispatch(const app_event_t *ev)
{
    /* 计数类事件在分发前就落账，避免订阅者漏订阅导致遥测失真 */
    if (ev->id == EV_AUDIO_OVERFLOW) {
        app_state_counter_inc(STATE_COUNTER_AUDIO_OVERFLOW);
    } else if (ev->id == EV_SD_FAULT) {
        app_state_counter_inc(STATE_COUNTER_SD_FAULT);
    }

    const size_t n = s_handler_count;
    for (size_t i = 0; i < n; i++) {
        if (s_handlers[i].fn != NULL && s_handlers[i].id == ev->id) {
            s_handlers[i].fn(ev, s_handlers[i].ctx);
        }
    }
}

/* 分发任务：回调在此上下文执行，禁止阻塞 */
static void event_task(void *arg)
{
    (void)arg;
    app_event_t ev;

    for (;;) {
        /* 等待必须有上限：这个任务是 wdt 订阅者，而「订阅者」只保证出了事能被发现，
         * 不保证有人替你喂狗。之前用 portMAX_DELAY 等队列集，空闲 10s 就 panic 重启
         * （真机实测：上电 11.5s 触发，现场是 IDLE1 在跑 —— 也就是真的没事可干）。
         * 1s 一轮既不影响 5ms 的入队到处理期限（有事件时立即返回），又远小于 10s 窗口。 */
        QueueSetMemberHandle_t member = xQueueSelectFromSet(s_set, pdMS_TO_TICKS(APP_EVENT_WDT_POLL_MS));

        /* esp_task_wdt_add() 发生在 xTaskCreate 返回之后，而新任务可能已经在另一核上跑
         * 起来了 —— 此时 status 不是 OK，喂狗会报 "task not found"。判 status 而不是赌顺序。 */
        if (esp_task_wdt_status(NULL) == ESP_OK) {
            (void)esp_task_wdt_reset();
        }

        if (member == NULL) {
            continue;
        }
        if (xQueueReceive(member, &ev, 0) != pdTRUE) {
            continue;
        }

        dispatch(&ev);

        /* 句柄所有权在总线：分发完全部订阅者后统一减一，归零自动回池 */
        if (event_carries_ref(ev.id)) {
            app_ref_release((app_ref_t *)ev.p.ptr);
        }
    }
}

app_err_t app_event_platform_init(void)
{
    if (s_queue != NULL) {
        return APP_OK;
    }
    s_queue = xQueueCreate(APP_EVENT_QUEUE_LEN, sizeof(app_event_t));
    s_refq = xQueueCreate(APP_EVENT_REF_QUEUE_LEN, sizeof(app_event_t));
    if (s_queue == NULL || s_refq == NULL) {
        APP_LOGE(TAG, "event_queue_fail", "len=%d ref_len=%d", APP_EVENT_QUEUE_LEN,
                 APP_EVENT_REF_QUEUE_LEN);
        return APP_ERR_NO_MEM;
    }

    /* 两条通道合成一个队列集，分发任务一次阻塞就能同时等它们，不需要两个任务抢 CPU */
    s_set = xQueueCreateSet(APP_EVENT_QUEUE_LEN + APP_EVENT_REF_QUEUE_LEN);
    if (s_set == NULL || xQueueAddToSet(s_queue, s_set) != pdPASS ||
        xQueueAddToSet(s_refq, s_set) != pdPASS) {
        APP_LOGE(TAG, "event_set_fail", "len=%d", APP_EVENT_QUEUE_LEN + APP_EVENT_REF_QUEUE_LEN);
        return APP_ERR_NO_MEM;
    }

    s_handler_count = 0;
    s_dropped = 0;
    s_ref_dropped = 0;
    s_seq = 0;
    return APP_OK;
}

app_err_t app_event_platform_start(void)
{
    if (s_set == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (s_started) {
        return APP_OK;
    }
    const app_err_t err = app_task_create(APP_TASK_EVT, event_task, NULL);
    if (err != APP_OK) {
        APP_LOGE(TAG, "event_task_fail", "err=%d", (int)err);
        return err;
    }
    s_started = true;
    return APP_OK;
}

app_err_t app_event_post(const app_event_t *ev)
{
    if (ev == NULL || s_queue == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    if ((int)ev->id < 0 || ev->id >= EV_ID_MAX) {
        return APP_ERR_INVALID_ARG;
    }

    app_event_t local = *ev;
    local.seq = ++s_seq;
    local.ts_ms = (uint32_t)(esp_timer_get_time() / 1000);

    /* 绝不阻塞生产者：满则丢最旧语义由调用方决定重试，这里只丢当前事件并计数 */
    if (xQueueSend(s_queue, &local, 0) != pdTRUE) {
        const uint32_t total = ++s_dropped;
        if (total % APP_EVENT_DROP_LOG_EVERY == 1U) {
            APP_LOGW(TAG, "event_dropped", "id=%d total=%" PRIu32, (int)ev->id, total);
        }
        return APP_ERR_BUSY;
    }
    return APP_OK;
}

app_err_t app_event_subscribe(app_event_id_t id, app_event_handler_t fn, void *ctx)
{
    if (fn == NULL || (int)id < 0 || id >= EV_ID_MAX) {
        return APP_ERR_INVALID_ARG;
    }
    if (s_handler_count >= APP_EVENT_MAX_HANDLERS) {
        APP_LOGE(TAG, "handler_table_full", "id=%d max=%d", (int)id, APP_EVENT_MAX_HANDLERS);
        return APP_ERR_NO_MEM;
    }
    s_handlers[s_handler_count].id = id;
    s_handlers[s_handler_count].fn = fn;
    s_handlers[s_handler_count].ctx = ctx;
    s_handler_count++;
    return APP_OK;
}

app_err_t app_event_unsubscribe(app_event_id_t id, app_event_handler_t fn)
{
    if (fn == NULL || (int)id < 0 || id >= EV_ID_MAX) {
        return APP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < s_handler_count; i++) {
        if (s_handlers[i].id != id || s_handlers[i].fn != fn) {
            continue;
        }
        /* 只清 fn 不清 ctx：分发任务可能刚读到 fn 正在调用，清掉 ctx 会让回调
         * 拿到 NULL。槽位不回收（count 只增），保持下标稳定，避免分发时错位。 */
        s_handlers[i].fn = NULL;
        return APP_OK;
    }
    return APP_ERR_NOT_FOUND;
}

app_err_t app_event_wait(app_event_t *out, uint32_t timeout_ms)
{
    if (out == NULL || s_queue == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    /* 分发任务已占用队列集，再从外面直接取会同它抢同一条队列，语义上不成立 */
    if (s_started) {
        return APP_ERR_INVALID_STATE;
    }
    const TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (xQueueReceive(s_queue, out, ticks) != pdTRUE) {
        return APP_ERR_TIMEOUT;
    }
    return APP_OK;
}

app_err_t app_event_post_ref(app_event_id_t id, app_ref_t *h)
{
    if (h == NULL || !event_carries_ref(id)) {
        return APP_ERR_INVALID_ARG;
    }

    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    ev.p.ptr = h;
    ev.seq = ++s_seq;
    ev.ts_ms = (uint32_t)(esp_timer_get_time() / 1000);

    /* 数据面不丢：满了就让生产者知道，由它决定等待还是明确失败 */
    if (xQueueSend(s_refq, &ev, 0) != pdTRUE) {
        const uint32_t total = __atomic_add_fetch(&s_ref_dropped, 1U, __ATOMIC_RELAXED);
        if ((total % 16U) == 1U) {
            APP_LOGW(TAG, "event_ref_full", "id=%d total=%" PRIu32, (int)id, total);
        }
        return APP_ERR_BUSY;
    }
    return APP_OK;
}

uint32_t app_event_ref_dropped_count(void)
{
    return __atomic_load_n(&s_ref_dropped, __ATOMIC_RELAXED);
}

uint32_t app_event_dropped_count(void)
{
    return s_dropped;
}

uint32_t app_event_queue_depth(void)
{
    return (s_queue == NULL) ? 0U : (uint32_t)uxQueueMessagesWaiting(s_queue);
}
