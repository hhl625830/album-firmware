/**
 * app_wifisetup.c — 设备端 Wi-Fi 配网覆盖页状态机（T35 非 UI 半块）
 *
 * 本文件只做三件事：
 *   ① 把 app_net 的异步扫描收敛成固定 12 条 PSRAM 表；
 *   ② 维护 SCAN → LIST → PASSWORD 的骨架状态；
 *   ③ 提供 paired 闸门。
 * 不接 UI、不发场景事件、不调 net_apply_wifi（T37）。
 */
#include "app_wifisetup.h"

#include <string.h>

#include "app_core.h"
#include "wifi_kbd.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

static const char *TAG = "app_wifisetup";

/* 扫描收敛轮询：100ms 一次，仅 SCANNING 期间运行；用 esp_timer 而不是新任务。
 * 回调只做 480B 拷贝 + post_ref，不做 IO。 */
#define WIFI_SCAN_POLL_MS 100U

static esp_timer_handle_t s_poll_timer = NULL;

static void wifi_setup_on_event(const app_event_t *ev, void *ctx);
static void poll_timer_cb(void *arg);
static void publish_result(void);
static void start_poll(void);
static void stop_poll(void);

/* 固定表：12×40B，一次分配。PSRAM 是硬要求 —— 内部 RAM 已 ~56%，
 * 这块不能挤占语音/photo 的连续栈。 */
static net_wifi_ap_t       *s_aps;
static uint8_t              s_ap_count;
static app_wifisetup_state_t s_state = APP_WIFISETUP_ST_IDLE;
static char                 s_target_ssid[33];
static char                 s_psk[65];
static bool                 s_shift;
static uint32_t             s_connect_deadline_ms;

/** 单任务状态机（后续在 UI/事件任务里调用），状态字段不加锁。 */
static void set_state(app_wifisetup_state_t st)
{
    s_state = st;
}

app_err_t app_wifisetup_init(void)
{
    if (s_aps == NULL) {
        s_aps = heap_caps_calloc(APP_WIFISETUP_MAX_AP, sizeof(net_wifi_ap_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_aps == NULL) {
            /* 不阻断开机：没有表就退化成「扫到了也存不下」，begin_scan 明确报 NO_MEM。 */
            APP_LOGW(TAG, "ap_table_alloc_fail", "bytes=%u",
                     (unsigned)(APP_WIFISETUP_MAX_AP * sizeof(net_wifi_ap_t)));
        }
    }
    if (s_poll_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = poll_timer_cb,
            .arg = NULL,
            .name = "wifi_scan_poll",
        };
        if (esp_timer_create(&args, &s_poll_timer) != ESP_OK) {
            s_poll_timer = NULL;
            APP_LOGW(TAG, "poll_timer_fail", "degrade=scan_never_converges");
        }
    }

    /* 两个入口都只订阅一次；重复 init 时 app_event_subscribe 会追加重复回调，
     * 因此先判状态：已就绪就直接返回。 */
    (void)app_event_subscribe(EV_UI_WIFI_OPEN, wifi_setup_on_event, NULL);
    (void)app_event_subscribe(EV_WIFI_CLOSE, wifi_setup_on_event, NULL);
    (void)app_event_subscribe(EV_WIFI_SELECT, wifi_setup_on_event, NULL);
    (void)app_event_subscribe(EV_WIFI_KEY, wifi_setup_on_event, NULL);
    (void)app_event_subscribe(EV_WIFI_CONNECT_RESULT, wifi_setup_on_event, NULL);
    (void)app_event_subscribe(EV_NET_UP, wifi_setup_on_event, NULL);

    s_ap_count = 0U;
    s_target_ssid[0] = '\0';
    memset(s_psk, 0, sizeof(s_psk));
    s_shift = false;
    s_connect_deadline_ms = 0U;
    set_state(APP_WIFISETUP_ST_IDLE);
    APP_LOGI(TAG, "ready", "ap_max=%u table=%s",
             (unsigned)APP_WIFISETUP_MAX_AP, (s_aps != NULL) ? "psram" : "none");
    return (s_aps != NULL) ? APP_OK : APP_ERR_NO_MEM;
}

app_wifisetup_state_t app_wifisetup_state(void)
{
    return s_state;
}

bool app_wifisetup_active(void)
{
    switch (s_state) {
    case APP_WIFISETUP_ST_SCANNING:
    case APP_WIFISETUP_ST_LIST:
    case APP_WIFISETUP_ST_PASSWORD:
    case APP_WIFISETUP_ST_CONNECTING:
    case APP_WIFISETUP_ST_SCAN_EMPTY:
    case APP_WIFISETUP_ST_SCAN_FAILED:
    case APP_WIFISETUP_ST_AUTH_FAILED:
    case APP_WIFISETUP_ST_CONNECT_TIMEOUT:
        return true;
    case APP_WIFISETUP_ST_IDLE:
    case APP_WIFISETUP_ST_CONNECTED:
    case APP_WIFISETUP_ST_CANCELLED:
    default:
        return false;
    }
}

app_err_t app_wifisetup_begin_scan(void)
{
    if (s_aps == NULL) {
        set_state(APP_WIFISETUP_ST_SCAN_FAILED);
        return APP_ERR_NO_MEM;
    }

    /* paired 闸门的第一道（第二道在设计上由入口/触摸层与 T37 状态机再校验）。
     * 未绑定只允许回原配网引导，绝不进入扫描列表（A15）。 */
    app_state_t st;
    if (app_state_get(&st) != APP_OK) {
        return APP_ERR_INVALID_STATE;
    }
    if (!st.paired) {
        APP_LOGW(TAG, "scan_denied", "reason=unpaired");
        set_state(APP_WIFISETUP_ST_IDLE);
        return APP_ERR_AUTH;
    }

    s_ap_count = 0U;
    s_target_ssid[0] = '\0';

    const app_err_t err = net_wifi_scan_start();
    if (err == APP_OK || err == APP_ERR_BUSY) {
        /* BUSY = 已有一轮在途，等价于「正在扫描」，不重复发起。 */
        set_state(APP_WIFISETUP_ST_SCANNING);
        return APP_OK;
    }

    set_state(APP_WIFISETUP_ST_SCAN_FAILED);
    return err;
}

app_err_t app_wifisetup_poll_scan(void)
{
    if (s_state != APP_WIFISETUP_ST_SCANNING) {
        return APP_ERR_INVALID_STATE;
    }

    switch (net_wifi_scan_state()) {
    case NET_WIFI_SCAN_RUNNING:
        return APP_OK;

    case NET_WIFI_SCAN_DONE: {
        if (s_aps == NULL) {
            set_state(APP_WIFISETUP_ST_SCAN_FAILED);
            return APP_ERR_NO_MEM;
        }
        s_ap_count = net_wifi_scan_copy(s_aps, APP_WIFISETUP_MAX_AP);
        set_state((s_ap_count > 0U) ? APP_WIFISETUP_ST_LIST : APP_WIFISETUP_ST_SCAN_EMPTY);
        APP_LOGI(TAG, "scan_result", "count=%u", (unsigned)s_ap_count);
        return APP_OK;
    }

    case NET_WIFI_SCAN_FAILED:
        s_ap_count = 0U;
        set_state(APP_WIFISETUP_ST_SCAN_FAILED);
        return APP_ERR_WIFI;

    case NET_WIFI_SCAN_IDLE:
    default:
        /* 从未 start 或状态被另一轮重置：不猜结果。 */
        return APP_ERR_INVALID_STATE;
    }
}

uint8_t app_wifisetup_scan_count(void)
{
    return (s_state == APP_WIFISETUP_ST_LIST || s_state == APP_WIFISETUP_ST_PASSWORD)
               ? s_ap_count
               : 0U;
}

app_err_t app_wifisetup_scan_item(uint8_t index, net_wifi_ap_t *out)
{
    if (out == NULL || s_aps == NULL || index >= s_ap_count) {
        return APP_ERR_INVALID_ARG;
    }
    *out = s_aps[index];
    return APP_OK;
}

app_err_t app_wifisetup_select(uint8_t index)
{
    if (s_state != APP_WIFISETUP_ST_LIST) {
        return APP_ERR_INVALID_STATE;
    }
    if (s_aps == NULL || index >= s_ap_count) {
        return APP_ERR_INVALID_ARG;
    }
    memcpy(s_target_ssid, s_aps[index].ssid, sizeof(s_target_ssid));
    s_target_ssid[sizeof(s_target_ssid) - 1] = '\0';
    set_state(APP_WIFISETUP_ST_PASSWORD);
    APP_LOGI(TAG, "select", "index=%u ssid_len=%u", (unsigned)index,
             (unsigned)strlen(s_target_ssid));
    return APP_OK;
}

app_err_t app_wifisetup_cancel(void)
{
    stop_poll();
    /* 退出立即清 SSID/PSK，不留未完成态。 */
    memset(s_target_ssid, 0, sizeof(s_target_ssid));
    memset(s_psk, 0, sizeof(s_psk));
    s_shift = false;
    s_connect_deadline_ms = 0U;
    s_ap_count = 0U;
    set_state(APP_WIFISETUP_ST_IDLE);
    APP_LOGI(TAG, "cancel", "state=idle");
    return APP_OK;
}

app_err_t app_wifisetup_key(uint8_t key)
{
    if (s_state != APP_WIFISETUP_ST_PASSWORD) {
        return APP_ERR_INVALID_STATE;
    }
    if (key == WIFI_KEY_SHIFT) {
        s_shift = !s_shift;
        return APP_OK;
    }
    if (key == WIFI_KEY_ESC) {
        return app_wifisetup_cancel();
    }
    if (key == WIFI_KEY_BKSP) {
        const size_t n = strnlen(s_psk, sizeof(s_psk) - 1U);
        if (n > 0U) {
            s_psk[n - 1U] = '\0';
        }
        return APP_OK;
    }
    if (key == WIFI_KEY_ENTER) {
        const app_err_t err = net_apply_wifi(s_target_ssid, s_psk);
        if (err != APP_OK) {
            set_state(APP_WIFISETUP_ST_AUTH_FAILED);
            return err;
        }
        set_state(APP_WIFISETUP_ST_CONNECTING);
        s_connect_deadline_ms = (uint32_t)((esp_timer_get_time() / 1000LL) + 20000LL);
        start_poll();
        return APP_OK;
    }
    if (wifi_kbd_is_printable(key)) {
        uint8_t ch = key;
        if (s_shift && ch >= 'a' && ch <= 'z') {
            ch = (uint8_t)(ch - 'a' + 'A');
        }
        const size_t n = strnlen(s_psk, sizeof(s_psk) - 1U);
        if (n < sizeof(s_psk) - 1U) {
            s_psk[n] = (char)ch;
            s_psk[n + 1U] = '\0';
        }
        s_shift = false;
        return APP_OK;
    }
    return APP_ERR_INVALID_ARG;
}

void app_wifisetup_connect_result(uint8_t cls)
{
    stop_poll();
    if (cls == 1U) {
        set_state(APP_WIFISETUP_ST_AUTH_FAILED);
        memset(s_psk, 0, sizeof(s_psk));
        return;
    }
    set_state(APP_WIFISETUP_ST_CONNECT_TIMEOUT);
}

const char *app_wifisetup_target_ssid(void)
{
    return s_target_ssid;
}

/* ---------------------------------------------------------- 事件 / 收敛 */

static void stop_poll(void)
{
    if (s_poll_timer != NULL) {
        (void)esp_timer_stop(s_poll_timer);
    }
}

static void start_poll(void)
{
    if (s_poll_timer == NULL) {
        return;
    }
    (void)esp_timer_stop(s_poll_timer);
    /* periodic 而不是 one-shot：结果未到就下一拍再看；收敛后 stop。 */
    if (esp_timer_start_periodic(s_poll_timer, (uint64_t)WIFI_SCAN_POLL_MS * 1000U) != ESP_OK) {
        APP_LOGW(TAG, "poll_start_fail", "ms=%u", (unsigned)WIFI_SCAN_POLL_MS);
    }
}

static void post_scan_failed(uint8_t cls)
{
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = EV_WIFI_SCAN_FAILED;
    ev.len = 1U;
    ev.p.raw[0] = cls;
    (void)app_event_post(&ev);
    APP_LOGW(TAG, "scan_failed", "class=%u", (unsigned)cls);
}

/**
 * 把已完成的结果发成句柄事件。列表先走 app_ui_model 的 PSRAM 表；
 * 本组件自己的 480B 表只用于 T36 选网时取 SSID。
 */
static void publish_result(void)
{
    switch (s_state) {
    case APP_WIFISETUP_ST_LIST: {
        app_ref_t *h = NULL;
        if (app_ref_alloc(sizeof(app_wifi_scan_payload_t), &h) != APP_OK || h == NULL) {
            /* 槽池满：保持 LIST 与 timer，下一拍重试（不降级成「扫描失败」骗用户）。 */
            APP_LOGW(TAG, "result_ref_busy", "retry_ms=%u", (unsigned)WIFI_SCAN_POLL_MS);
            return;
        }
        const uint8_t n = s_ap_count;
        app_wifi_scan_payload_t *p = (app_wifi_scan_payload_t *)app_ref_data(h);
        memset(p, 0, sizeof(*p));
        p->count = n;
        if (s_aps != NULL && n > 0U) {
            memcpy(p->ap, s_aps, (size_t)n * sizeof(p->ap[0]));
        }
        if (app_ref_commit(h, sizeof(*p)) != APP_OK ||
            app_event_post_ref(EV_WIFI_SCAN_RESULT, h) != APP_OK) {
            app_ref_release(h); /* 所有权未移交，必须自己还槽 */
            APP_LOGW(TAG, "result_post_fail", "count=%u", (unsigned)s_ap_count);
            return;
        }
        stop_poll();
        s_ap_count = 0U; /* 表已交给 ui_model，避免下次进入看到旧列表 */
        APP_LOGI(TAG, "result_posted", "count=%u", (unsigned)n);
        break;
    }

    case APP_WIFISETUP_ST_SCAN_EMPTY:
        post_scan_failed(0U);
        stop_poll();
        break;

    case APP_WIFISETUP_ST_SCAN_FAILED:
        post_scan_failed(1U);
        stop_poll();
        break;

    case APP_WIFISETUP_ST_SCANNING:
    case APP_WIFISETUP_ST_IDLE:
    default:
        break; /* 还在扫描 / 已退出：等下一拍或不再动作 */
    }
}

static void poll_timer_cb(void *arg)
{
    (void)arg;
    if (s_state == APP_WIFISETUP_ST_CONNECTING) {
        const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000LL);
        if (s_connect_deadline_ms != 0U && (int32_t)(now - s_connect_deadline_ms) >= 0) {
            app_wifisetup_connect_result(2U);
            app_event_t ev = {0};
            ev.id = EV_WIFI_CONNECT_RESULT;
            ev.len = 1;
            ev.p.raw[0] = 2U;
            (void)app_event_post(&ev);
        }
        return;
    }
    if (s_state == APP_WIFISETUP_ST_SCANNING) {
        (void)app_wifisetup_poll_scan();
    }
    publish_result();
}

static void wifi_setup_on_event(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL) {
        return;
    }

    if (ev->id == EV_NET_UP) {
        if (s_state == APP_WIFISETUP_ST_CONNECTING) {
            set_state(APP_WIFISETUP_ST_CONNECTED);
            memset(s_psk, 0, sizeof(s_psk));
            s_connect_deadline_ms = 0U;
            stop_poll();
            app_event_t close = {0};
            close.id = EV_WIFI_CLOSE;
            (void)app_event_post(&close);
        }
        return;
    }

    if (ev->id == EV_WIFI_SELECT) {
        if (ev->len > 0U) {
            (void)app_wifisetup_select(ev->p.raw[0]);
        }
        return;
    }

    if (ev->id == EV_WIFI_KEY) {
        if (ev->len > 0U) {
            (void)app_wifisetup_key(ev->p.raw[0]);
        }
        return;
    }

    if (ev->id == EV_WIFI_CONNECT_RESULT) {
        if (s_state == APP_WIFISETUP_ST_CONNECTING ||
            s_state == APP_WIFISETUP_ST_PASSWORD) {
            app_wifisetup_connect_result(ev->len > 0U ? ev->p.raw[0] : 2U);
        }
        return;
    }

    if (ev->id == EV_WIFI_CLOSE) {
        (void)app_wifisetup_cancel();
        return;
    }
    if (ev->id != EV_UI_WIFI_OPEN) {
        return;
    }

    const app_err_t err = app_wifisetup_begin_scan();
    if (err == APP_OK) {
        start_poll();
    } else if (err == APP_ERR_AUTH) {
        /* 未绑定：app_ui_model 已回原配网引导；这里不扫描也不报错。 */
        APP_LOGW(TAG, "open_denied", "reason=unpaired");
    } else {
        set_state(APP_WIFISETUP_ST_SCAN_FAILED);
        post_scan_failed(1U);
    }
}
