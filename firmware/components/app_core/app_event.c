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
/* 上限按「事件 × 域」增长，不是按域数：ui_model 一域就订阅 40 个事件（V1.9 后），
 * photo 11、cand 4、wifisetup 6，加上 audio/display/net/pair/voice/mqtt/ota，
 * 已绑定态开机静态订阅实测 72 个 —— 旧上限 64 导致 voice/mqtt/ota 的订阅静默失败
 * （真机 2026-12-16：handler_table_full id=22/17/11/0，voice 收不到配对/照片就绪）。
 * 96 = 72 + 24 余量，留给后续域；槽位每个 12B，多出的 32 槽仅 384B .bss。 */
#define APP_EVENT_MAX_HANDLERS   96
#define APP_EVENT_DROP_LOG_EVERY 64
/* 分发任务等队列集的上限：既是喂狗节拍，也是「空闲时多久醒一次」的开销上限 */
#define APP_EVENT_WDT_POLL_MS    1000
/* 单个订阅者回调超过 1ms 即记为慢：app_event 是 prio15 实时域、期限 5ms，
 * 一个 handler 卡住会串行拖住后面所有订阅者。打点只观测不干预（不改调度、
 * 不跳过订阅者），把「谁是慢订阅者」从猜变成日志里的数字。 */
#define APP_EVENT_SLOW_HANDLER_US 1000U
#define APP_EVENT_SLOW_LOG_EVERY  16U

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
/* 慢订阅者观测：总数 + 历史最慢单次(us) + 那次的事件 id。单写者=分发任务，无需原子。 */
static uint32_t       s_slow_calls;
static uint32_t       s_slow_max_us;
static uint16_t       s_slow_max_id;

/* 丢弃按类计数：控制面满即丢是设计，但「丢的是配对成功还是闲聊状态」后果天差地别。
 * 分类精确列举核心事件，新事件默认 OTHER —— 追加事件 ID 时不会错分、无需改这里。 */
typedef enum {
    EVT_DROP_VOICE = 0,
    EVT_DROP_PHOTO,
    EVT_DROP_NET,
    EVT_DROP_PAIR,
    EVT_DROP_WIFI,
    EVT_DROP_UI,
    EVT_DROP_OTHER,
    EVT_DROP_CAT_MAX
} evt_drop_cat_t;

static uint32_t s_dropped_by_cat[EVT_DROP_CAT_MAX];

static evt_drop_cat_t drop_cat(app_event_id_t id)
{
    switch (id) {
    case EV_VOICE_WAKE: case EV_VOICE_LISTENING: case EV_VOICE_ASR_TEXT:
    case EV_VOICE_MUTED: case EV_VOICE_MUTE_TOGGLE: case EV_VOICE_RECORDING:
    case EV_VOICE_IDLE: case EV_VOICE_ERR_ASR: case EV_VOICE_ERR_NET:
    case EV_VOICE_OFFLINE:
        return EVT_DROP_VOICE;
    case EV_SEARCH_START: case EV_SEARCH_RESULT: case EV_SEARCH_NOT_FOUND:
    case EV_SEARCH_DEGRADED: case EV_PHOTO_READY: case EV_PHOTO_FAIL:
    case EV_PHOTO_LOADING: case EV_PHOTO_BROWSE: case EV_PHOTO_RENDER_RESULT:
    case EV_CACHE_EVICT: case EV_CACHE_LOW_SPACE: case EV_NEW_PHOTO_HINT:
        return EVT_DROP_PHOTO;
    case EV_NET_UP: case EV_NET_DOWN: case EV_NET_PROV_NEEDED:
    case EV_CMD_NUDGE: case EV_OTA_AVAILABLE: case EV_OTA_PROGRESS:
    case EV_OTA_FAILED: case EV_OTA_ROLLED_BACK:
        return EVT_DROP_NET;
    case EV_PAIR_PROGRESS: case EV_PAIR_BOUND: case EV_PAIR_KEY:
    case EV_PAIR_CODE: case EV_NET_CLAIM_CODE:
    case EV_UI_UNBIND_HOLD: case EV_UI_UNBIND_ASK: case EV_UI_UNBIND_CHOICE:
        return EVT_DROP_PAIR;
    case EV_WIFI_SCAN_FAILED: case EV_WIFI_SELECT: case EV_WIFI_KEY:
    case EV_WIFI_CONNECT_RESULT: case EV_WIFI_CLOSE:
    case EV_WIFI_SCAN_RESULT: /* 数据面满走 ref_dropped，这里只兜住误投控制面 */
        return EVT_DROP_WIFI;
    case EV_UI_SELECT: case EV_UI_SHOW_QR: case EV_UI_DEBUG_SCENE:
    case EV_DISPLAY_CONFIG: case EV_KEY_ACTION: case EV_UI_FAULT_RECOVER:
    case EV_UI_WIFI_OPEN: case EV_UI_PROV_HINT:
        return EVT_DROP_UI;
    default:
        return EVT_DROP_OTHER; /* EV_AUDIO_OVERFLOW / EV_SD_FAULT 等，各自已有状态计数器 */
    }
}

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
            /* 回调耗时打点：只为定位慢订阅者，不改变分发语义。esp_timer 读在
             * CPU0 的计时任务外是安全的纯读，开销远小于 1ms 阈值。
             * 慢日志按每 16 次打一条，避免慢订阅者持续超时把串口淹掉。 */
            const int64_t t0 = esp_timer_get_time();
            s_handlers[i].fn(ev, s_handlers[i].ctx);
            const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
            if (us > APP_EVENT_SLOW_HANDLER_US) {
                s_slow_calls++;
                if (us > s_slow_max_us) {
                    s_slow_max_us = us;
                    s_slow_max_id = (uint16_t)ev->id;
                }
                if ((s_slow_calls % APP_EVENT_SLOW_LOG_EVERY) == 1U) {
                    APP_LOGW(TAG, "handler_slow", "id=%d us=%u total=%u max=%u max_id=%d",
                             (int)ev->id, (unsigned)us, (unsigned)s_slow_calls,
                             (unsigned)s_slow_max_us, (int)s_slow_max_id);
                }
            }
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

        /* 1s 节拍上做饥饿扫描：频率正好对齐「连续两拍 = 2 秒」的判读口径，
         * 且复用本任务已有的周期唤醒，不新建任务。有事件时不扫（保持 5ms 期限）。 */
        if (member == NULL) {
            (void)app_task_starve_scan();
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
    s_slow_calls = 0;
    s_slow_max_us = 0;
    s_slow_max_id = 0;
    for (size_t i = 0; i < (size_t)EVT_DROP_CAT_MAX; i++) {
        s_dropped_by_cat[i] = 0U;
    }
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
        (void)__atomic_add_fetch(&s_dropped_by_cat[(uint8_t)drop_cat(ev->id)], 1U,
                                 __ATOMIC_RELAXED);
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

void app_event_slow_stats(uint32_t *calls, uint32_t *max_us, uint32_t *max_id)
{
    /* 单写者（分发任务）→ 这里只读三个单词，读到的可能不是同一拍的一致快照；
     * 遥测是慢变量、只做趋势判断，不需要严格原子。 */
    if (calls  != NULL) { *calls  = s_slow_calls; }
    if (max_us != NULL) { *max_us = s_slow_max_us; }
    if (max_id != NULL) { *max_id = (uint32_t)s_slow_max_id; }
}

/* 顺序对齐 evt_drop_cat_t：voice/photo/net/pair/wifi/ui/other */
void app_event_dropped_by_cat(uint32_t out[7])
{
    static const uint8_t idx[EVT_DROP_CAT_MAX] = {
        EVT_DROP_VOICE, EVT_DROP_PHOTO, EVT_DROP_NET, EVT_DROP_PAIR,
        EVT_DROP_WIFI, EVT_DROP_UI, EVT_DROP_OTHER
    };
    for (uint8_t i = 0; i < (uint8_t)EVT_DROP_CAT_MAX; i++) {
        out[i] = __atomic_load_n(&s_dropped_by_cat[idx[i]], __ATOMIC_RELAXED);
    }
}
