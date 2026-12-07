/**
 * app_mqtt.c — 命令加速器（见 app_mqtt.h）
 *
 * 全文件只有一件事：把「云端说有命令」翻译成一个 EV_CMD_NUDGE 事件。
 * 曾经这里放着完整的「拉取 → 解析 → 准入 → 分发 → ack」实现，那是执行者还不存在
 * 时的占位；现在执行者（app_photo 的 cmd_exec）已就位，两套实现必须删掉一套 ——
 * 否则同一条命令会出现两个 generation floor、两次 ack、两种失败处置。
 *
 * M2（本期）：已配对态接 EMQX broker，订阅本设备专属 topic，只收「有命令」的通知。
 * broker 连不上时轮询主链路照常工作，MQTT 从不参与命令正确性。
 *
 * 文件分两半：
 *   - 上半是 mqtt_broker_url_from_base() 纯函数，不碰任何 ESP API，host 可测；
 *   - 下半（#ifndef APP_MQTT_HOST_ONLY）是固件侧任务与事件回调。
 * host 单测用 -DAPP_MQTT_HOST_ONLY 只编上半，避免把 esp-mqtt 拉进 host 链接。
 */
#include "app_mqtt.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------- 纯函数（host 可测） */

/** 大小写不敏感的定长 scheme 比较（不引 POSIX strings.h，保持纯 C11） */
static bool mqtt_scheme_is(const char *s, size_t len, const char *want)
{
    if (strlen(want) != len) {
        return false;
    }
    for (size_t i = 0U; i < len; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != want[i]) {
            return false;
        }
    }
    return true;
}

app_err_t mqtt_broker_url_from_base(const char *base, char *out, size_t cap)
{
    if (base == NULL || out == NULL || cap == 0U) {
        return APP_ERR_INVALID_ARG;
    }
    out[0] = '\0';

    /* 只认 http/https + "://"：其它形状不臆造地址，交给调用方放弃连接 */
    const char *sep = strstr(base, "://");
    if (sep == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    const size_t scheme_len = (size_t)(sep - base);
    if (!mqtt_scheme_is(base, scheme_len, "http") &&
        !mqtt_scheme_is(base, scheme_len, "https")) {
        return APP_ERR_INVALID_ARG;
    }

    const char *host = sep + 3U;
    if (*host == '\0' || *host == '/' || *host == '?' || *host == '[') {
        return APP_ERR_INVALID_ARG; /* 空 host；IPv6 literal 本期不支持，也不臆造 */
    }
    /* userinfo（user:pass@host）会被误当成 host：宁可拒绝也不猜 */
    for (const char *p = host; *p != '\0' && *p != '/' && *p != '?'; p++) {
        if (*p == '@') {
            return APP_ERR_INVALID_ARG;
        }
    }

    size_t host_len = 0U;
    while (host[host_len] != '\0' && host[host_len] != '/' &&
           host[host_len] != '?' && host[host_len] != '#' &&
           host[host_len] != ':') {
        host_len++;
    }
    if (host_len == 0U) {
        return APP_ERR_INVALID_ARG;
    }

    /* 端口固定 1883：丢弃 base_url 的原端口与 path（本期明文，不上 TLS） */
    const int n = snprintf(out, cap, "mqtt://%.*s:1883", (int)host_len, host);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return APP_ERR_NO_MEM;
    }
    return APP_OK;
}

#ifndef APP_MQTT_HOST_ONLY

/* -------------------------------------------------------------- 固件侧实现 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_event.h"
/* IDF 6.1 的 esp-mqtt 是托管组件 espressif/mqtt，头文件名为 mqtt_client.h
 * （旧内置组件叫 esp_mqtt_client.h）。REQUIRES 里组件名仍是 mqtt。 */
#include "mqtt_client.h"

#include "app_core.h"
#include "app_net.h"

static const char *TAG = "app_mqtt";

/* 退避序列：1→2→4→8→30s 封顶。不做 16s 是为了避免一次超长的无谓等待。 */
static const uint32_t s_backoff_ms[] = {1000U, 2000U, 4000U, 8000U, 30000U};

static bool          s_started;
static volatile bool s_connected;
static volatile bool s_mqtt_down;   /* MQTT_EVENT_DISCONNECTED 置位 */
static volatile bool s_net_changed; /* EV_NET_UP 置位：跳过退避、立即重试 */

/**
 * MQTT 事件回调运行在 esp-mqtt 内部任务上下文，不在 APP_TASK_MQTT 里。
 * 纪律（设计 §7.3）：只置标志 + 唤醒；topic 精确匹配时只调 mqtt_notify_pending()。
 * 不解析 payload、不做 HTTP、不 ack、不做大块分配 —— 回调里多打一行 payload 日志
 * 就可能把 20ms 音频帧节拍顶过去。
 */
static void on_mqtt_event(void *args, esp_event_base_t base, int32_t id, void *data)
{
    (void)base;
    const esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
    if (ev == NULL) {
        return;
    }
    const char *topic = (const char *)args;

    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        s_mqtt_down = false;
        if (topic != NULL) {
            /* 订阅失败（ACL 拒绝/太早）只记一条，不在这里重试：重连由退避统一管 */
            if (esp_mqtt_client_subscribe(ev->client, topic, 0) < 0) {
                APP_LOGW(TAG, "subscribe_fail", "topic=%s", topic);
            }
        }
        (void)app_task_notify(APP_TASK_MQTT);
        break;

    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        s_mqtt_down = true;
        (void)app_task_notify(APP_TASK_MQTT);
        break;

    case MQTT_EVENT_DATA:
        /* 精确匹配，不走通配符语义；ev->data 一个字节都不读 */
        if (topic != NULL && ev->topic != NULL &&
            ev->topic_len == strlen(topic) &&
            memcmp(ev->topic, topic, ev->topic_len) == 0) {
            (void)mqtt_notify_pending();
        }
        break;

    case MQTT_EVENT_ERROR:
        /* 具体原因由 esp-mqtt 自己打；这里不重复打，避免断网时日志刷屏 */
        break;

    default:
        break;
    }
}

/** EV_NET_UP 在 app_core 分发任务上下文：只置标志 + 唤醒，禁止任何 IO */
static void on_net_up(const app_event_t *ev, void *ctx)
{
    (void)ev;
    (void)ctx;
    s_net_changed = true;
    (void)app_task_notify(APP_TASK_MQTT);
}

/**
 * 退避等待；被 app_task_notify 唤醒时返回 true（调用方应重置退避、立即重试）。
 * 用计数型任务通知而不是轮询，断网期间不空转、不占 CPU。
 */
static bool mqtt_backoff_wait(uint32_t wait_ms)
{
    s_net_changed = false;
    (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    return s_net_changed;
}

/** 1→2→4→8→30→30…：只前进到下一档，避免浮点与取整 */
static uint32_t mqtt_backoff_next(uint32_t cur)
{
    for (size_t i = 0U; i < sizeof(s_backoff_ms) / sizeof(s_backoff_ms[0]); i++) {
        if (s_backoff_ms[i] > cur) {
            return s_backoff_ms[i];
        }
    }
    return s_backoff_ms[sizeof(s_backoff_ms) / sizeof(s_backoff_ms[0]) - 1U];
}

static void mqtt_task(void *arg)
{
    (void)arg;

    /* 栈只有 8192B：三个缓冲合计约 900B，config 在循环内复用同一块栈，
     * 没有任何大块局部数组或递归，esp-mqtt 的缓冲另由堆分配（1024/512B）。 */
    char broker[160];
    char topic[96];
    char token[APP_NET_TOKEN_MAX];

    const char *did = net_device_id();
    if (did == NULL || did[0] == '\0') {
        APP_LOGE(TAG, "no_device_id", "stage=mqtt_task");
        app_task_mark_deleted(APP_TASK_MQTT);
        vTaskDelete(NULL);
        return;
    }
    if (mqtt_broker_url_from_base(net_base_url(), broker, sizeof(broker)) != APP_OK) {
        APP_LOGW(TAG, "broker_url_invalid", "base=%s", net_base_url());
        app_task_mark_deleted(APP_TASK_MQTT);
        vTaskDelete(NULL);
        return;
    }
    (void)snprintf(topic, sizeof(topic), "album/v1/devices/%s/cmd-nudge", did);

    const app_err_t sub_err = app_event_subscribe(EV_NET_UP, on_net_up, NULL);
    if (sub_err != APP_OK) {
        /* 订阅失败不致命：下面的 net_is_online() 1s 兜底轮询仍能恢复 */
        APP_LOGW(TAG, "net_up_sub_fail", "err=%d", (int)sub_err);
    }

    uint32_t backoff_ms = s_backoff_ms[0];
    bool was_online = false;

    for (;;) {
        /* 1) 只在线时连：断网期间不占 socket、不发 DNS、不打连接失败日志 */
        while (!net_is_online()) {
            was_online = false;
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        }
        if (!was_online) {
            was_online = true;
            backoff_ms = s_backoff_ms[0]; /* 上线即重置退避 */
        }

        /* 2) 确认有票再取快照（net_ensure_token 可能阻塞一次 HTTP；这是
         *    MQTT 任务自己的上下文：core0 / prio7 / 无 WDT，允许 socket 阻塞）。
         *    net_token_copy 只拷字节、不隐式触发续期，见 app_net.h。 */
        app_err_t err = net_ensure_token();
        if (err == APP_OK) {
            err = net_token_copy(token, sizeof(token));
        }
        if (err != APP_OK) {
            APP_LOGW(TAG, "token_unready", "err=%d wait_ms=%u", (int)err, (unsigned)backoff_ms);
            if (!mqtt_backoff_wait(backoff_ms)) {
                backoff_ms = mqtt_backoff_next(backoff_ms);
            } else {
                backoff_ms = s_backoff_ms[0];
            }
            continue;
        }

        /* 3) 建 client：明文 TCP，不配 TLS（内部 RAM 极紧，省 mbedtls 接收缓冲） */
        /* espressif/mqtt 1.x 的缓冲字段是嵌套的 buffer.size / buffer.out_size；
         * 本版本已无 queue_length（改用 outbox.limit，默认够用，不设为宜）。
         * 压到 1024/512 是为了把内部 RAM 占用降到最低（见文件头）。 */
        const esp_mqtt_client_config_t cfg = {
            .broker.address.uri = broker,
            .credentials.client_id = did,
            .credentials.username = did,
            .credentials.authentication.password = token,
            .buffer.size = 1024,
            .buffer.out_size = 512,
        };
        s_mqtt_down = false;
        s_net_changed = false;
        esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
        if (client == NULL) {
            APP_LOGW(TAG, "client_init_fail", "wait_ms=%u", (unsigned)backoff_ms);
            if (!mqtt_backoff_wait(backoff_ms)) {
                backoff_ms = mqtt_backoff_next(backoff_ms);
            } else {
                backoff_ms = s_backoff_ms[0];
            }
            continue;
        }
        (void)esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID,
                                             on_mqtt_event, (void *)topic);
        if (esp_mqtt_client_start(client) != ESP_OK) {
            (void)esp_mqtt_client_destroy(client);
            APP_LOGW(TAG, "client_start_fail", "wait_ms=%u", (unsigned)backoff_ms);
            if (!mqtt_backoff_wait(backoff_ms)) {
                backoff_ms = mqtt_backoff_next(backoff_ms);
            } else {
                backoff_ms = s_backoff_ms[0];
            }
            continue;
        }

        /* 4) 等断开 / 网络变化。1s 兜底检查是为了不依赖事件必然到达 */
        for (;;) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            if (s_mqtt_down || s_net_changed || !net_is_online()) {
                break;
            }
        }

        /* 5) stop/destroy 都在本任务上下文：esp-mqtt 会 join 内部任务，
         *    返回后回调不再触发，topic（本栈帧）也就不会被悬空引用。 */
        (void)esp_mqtt_client_stop(client);
        (void)esp_mqtt_client_destroy(client);
        client = NULL;
        s_connected = false;

        if (!s_net_changed && net_is_online()) {
            APP_LOGW(TAG, "mqtt_reconnect_in", "ms=%u", (unsigned)backoff_ms);
            if (!mqtt_backoff_wait(backoff_ms)) {
                backoff_ms = mqtt_backoff_next(backoff_ms);
            } else {
                backoff_ms = s_backoff_ms[0];
            }
        } else {
            backoff_ms = s_backoff_ms[0]; /* EV_NET_UP / 网络恢复：立刻重试 */
        }
    }
}

app_err_t mqtt_start(void)
{
    if (s_started) {
        return APP_OK;
    }
    s_started = true;

    if (!net_is_paired()) {
        /* 未配对不建任务：省 8KB 栈，也不让配网阶段出现无意义的连接失败日志。
         * 配对成功后会经 APP_TASK_PAIR_REBOOT 重启，重启时再走这里。 */
        APP_LOGI(TAG, "deferred", "stage=M2 reason=not_paired");
        return APP_OK;
    }

    const app_err_t err = app_task_create(APP_TASK_MQTT, mqtt_task, NULL);
    if (err != APP_OK) {
        APP_LOGW(TAG, "task_create_fail", "err=%d", (int)err);
        s_started = false; /* 允许下次重试 */
        return err;
    }
    APP_LOGI(TAG, "started", "stage=M2 reason=paired");
    return APP_OK;
}

app_err_t mqtt_notify_pending(void)
{
    app_event_t ev = {0};
    ev.id = EV_CMD_NUDGE;

    const app_err_t err = app_event_post(&ev);
    if (err != APP_OK) {
        /* 控制面队列满会丢这一条，但命令仍在服务端排队，下一轮 poll 照样拿到。
         * 这就是「MQTT 只是加速器」的具体含义：不必重试，也不必报错。 */
        APP_LOGW(TAG, "nudge_dropped", "err=%d", (int)err);
    }
    return APP_OK;
}

app_err_t mqtt_publish_state(void)
{
    return APP_ERR_NOT_SUPPORTED;
}

bool mqtt_is_connected(void)
{
    /* 只作诊断：设备在线的唯一事实仍是 pending 轮询刷新 last_seen_at */
    return s_connected;
}

#endif /* APP_MQTT_HOST_ONLY */
