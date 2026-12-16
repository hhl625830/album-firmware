/**
 * app_net.c — Wi-Fi / HTTPS / 设备令牌 / 时间同步（开发文档 §4.1）
 *
 * 三件容易做错的事，这里都写死了：
 *   1. **令牌续期**：设备令牌 24h，靠配对时的 device_secret 换新的。没有这条路，
 *      相框第二天就黑屏。换令牌走裸 http_request（不重试），避免与重试策略递归。
 *   2. **时间不可信时不能信 exp**：SNTP 没同步前系统时间是 1970，算出来的剩余寿命
 *      恒为"还很久"，所以时间不可信时一律以 401 为准，不去猜。
 *   3. **响应缓冲进 PSRAM**：内部 SRAM 只留给 DMA。缓冲按需翻倍，硬上限 64KB，
 *      超了返回 NO_MEM 而不是把堆吃光。
 *
 * 线程约束：只允许 net 任务与照片任务调用；共享凭据用互斥锁保护。
 */
#include "app_net.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_system.h" /* esp_restart：MODE 长按 3s 重配网 */
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "nvs.h"

#include "app_core.h"
#include "wifi_kbd.h"
#include "app_json.h"
#include "app_key.h"
#include "http_slot.h"
#include "wifi_ps_policy.h"
#include "prov_http.h"
#include "provision.h"
#include "net_retry.h"

static const char *TAG = "app_net";

/* 这两个静态函数的定义在 net_init() 之后，先声明再在 net_init 里引用 */
static void on_key_action(const app_event_t *ev, void *ctx);
static void qr_payload_refresh(void);

#ifndef APP_NET_BASE_URL_DEFAULT
#define APP_NET_BASE_URL_DEFAULT "http://127.0.0.1:8000"
#endif
#ifndef APP_NET_WIFI_SSID_DEFAULT
#define APP_NET_WIFI_SSID_DEFAULT "" /* 生产由配网写入 NVS，编译期不硬编码 */
#endif

#define NVS_NS            "app_net"
#define NVS_KEY_SSID      "wifi_ssid"
#define NVS_KEY_PASS      "wifi_pass"
#define NVS_KEY_BASE_URL  "base_url"
#define NVS_KEY_DEV_ID    "dev_id"
#define NVS_KEY_DEV_SEC   "dev_sec"
#define NVS_KEY_DEV_TOKEN "dev_tok"
#define NVS_KEY_TOKEN_EXP "tok_exp"

#define URL_MAX 320U

typedef struct {
    char    device_id[APP_NET_ID_MAX];
    char    device_secret[APP_NET_SECRET_MAX];
    char    token[APP_NET_TOKEN_MAX];
    int64_t token_exp_s; /* unix 秒；0 = 未知 */
} net_cred_t;

static net_cred_t        s_cred;
static char              s_base_url[160] = APP_NET_BASE_URL_DEFAULT;
/* 当前基址来自 NVS 覆盖还是编译期默认：只用于开机日志判读
 * （NVS 覆盖会永久压住编译期默认值，排查时必须知道是哪一边在生效） */
static bool              s_base_url_from_nvs;
static SemaphoreHandle_t s_lock;
static volatile bool     s_online;
static net_backoff_t     s_reconnect;

/* HTTP client 槽位：按「当前任务句柄」分槽，一任务一条 keep-alive 连接。
 * 绝不共享一把 client + mutex —— ota(prio2) 持锁下载会卡住 voice(prio19)。
 * 槽满则退化成 init/use/cleanup，正确性优先于握手收益。
 *
 * 链路代际在断网/重连时递增：持有旧 socket 的槽在下次请求前 close() 传输层，
 * 不在事件回调里碰别的任务的 client（会踩并发）。 */
static const void                 *s_slot_owner[HTTP_SLOT_MAX];
static char                        s_slot_host[HTTP_SLOT_MAX][128];
static uint32_t                    s_slot_epoch[HTTP_SLOT_MAX];
static esp_http_client_handle_t    s_http_cli[HTTP_SLOT_MAX];
static volatile uint32_t           s_link_epoch = 1U;
static portMUX_TYPE                s_slot_mux = portMUX_INITIALIZER_UNLOCKED;
/* 断线回调只置这个标志 + 通知 net_worker；退避等待绝不放在 esp_event 回调里，
 * 否则最长 60s 的 vTaskDelay 会把 GOT_IP / 配对 / OTA 事件全部按住。 */
static volatile bool     s_reconnect_pending;
/* SNTP 只 init 一次：每次 sync 都 init/deinit 会重复解析 NTP 服务器与重建套接字。
 * 仅由 net_worker 单任务访问，无需加锁。 */
static bool              s_sntp_started;
static void sntp_stop(void);

/**
 * NVS 里有没有 Wi-Fi 凭据（热路径用的缓存，权威值仍以 net_status() 读 NVS 为准）。
 *
 * 存在的理由：配对任务每 200ms 醒一次，判断「现在能不能提交配对码」；
 * 走 net_status() 就是每 200ms 一次 nvs_open + nvs_get_str，白烧 flash 且会
 * 和 net 任务抢 NVS 锁。这个标志只在三个真正的写点翻：开机读凭据、写入、清除。
 */
static volatile bool     s_has_wifi;

/* SoftAP 配网：httpd 回调只写这两个字段 + notify，真正的 AP→STA 切换在 net 任务里做。
 * 不能在 httpd 回调里停 httpd（会自己把自己停掉），这是这条边界的唯一理由。 */
static prov_creds_t      s_prov_creds;
static volatile bool     s_prov_done;
static char              s_ap_ssid[32]; /* 配网热点名，给 net_status 自检用（与 wifi_ap ssid 同宽） */
static volatile bool     s_prov_mode;   /* 配网进行中：抑制 STA 自动重连 */
static esp_netif_t      *s_netif;
static uint32_t          s_rotate_fail;

/* V1.9 T35：扫描结果固定缓存（12×40B，静态内部 RAM 之外没有额外分配）。
 * 只由 esp_event 回调写、由 UI 任务读，portMUX 保护整块快照。
 * 结构里没有 BSSID —— 驱动记录只在本文件的 scan_cache_store() 里短暂存在。 */
/* 12×40B=480B，首次扫描时从 PSRAM 取；内部 RAM 只留指针与计数（<16B）。 */
static net_wifi_ap_t         *s_scan_ap;
static uint8_t                s_scan_count;
static net_wifi_scan_state_t  s_scan_state = NET_WIFI_SCAN_IDLE;
static portMUX_TYPE           s_scan_mux = portMUX_INITIALIZER_UNLOCKED;

/* ------------------------------------------------------------------ NVS */

static void creds_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }

    size_t len = sizeof(s_cred.device_id);
    (void)nvs_get_str(h, NVS_KEY_DEV_ID, s_cred.device_id, &len);
    len = sizeof(s_cred.device_secret);
    (void)nvs_get_str(h, NVS_KEY_DEV_SEC, s_cred.device_secret, &len);
    len = sizeof(s_cred.token);
    (void)nvs_get_str(h, NVS_KEY_DEV_TOKEN, s_cred.token, &len);

    int64_t exp = 0;
    if (nvs_get_i64(h, NVS_KEY_TOKEN_EXP, &exp) == ESP_OK) {
        s_cred.token_exp_s = exp;
    }

    char url[sizeof(s_base_url)];
    len = sizeof(url);
    if (nvs_get_str(h, NVS_KEY_BASE_URL, url, &len) == ESP_OK && url[0] != '\0') {
        memcpy(s_base_url, url, sizeof(s_base_url));
        s_base_url_from_nvs = true;
    }

    nvs_close(h);
}

static void creds_store(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        APP_LOGW(TAG, "nvs_open_fail", "stage=creds_store");
        return;
    }
    (void)nvs_set_str(h, NVS_KEY_DEV_ID, s_cred.device_id);
    (void)nvs_set_str(h, NVS_KEY_DEV_SEC, s_cred.device_secret);
    (void)nvs_set_str(h, NVS_KEY_DEV_TOKEN, s_cred.token);
    (void)nvs_set_i64(h, NVS_KEY_TOKEN_EXP, s_cred.token_exp_s);
    (void)nvs_commit(h);
    nvs_close(h);
}

/* ------------------------------------------------------------ Wi-Fi 事件 */

/**
 * 按当前链路状态刷新 Wi-Fi PS。集中在一处，避免「GOT_IP 开了、断线忘了关」
 * 这种状态散落导致的配网失败。判据本身是纯逻辑（wifi_ps_policy），host 穷举过。
 *
 * esp_wifi_set_ps 只是给驱动设一个标志、非阻塞，可以在事件回调里调；但真正
 * 生效按 DTIM 周期算，MIN_MODEM 会增加下行时延（MQTT 命令 ack 门禁 ≤300ms），
 * 这项需要真机实测确认 AP 的 DTIM 间隔没把 ack 顶过线。
 */
static void wifi_ps_refresh(void)
{
    const bool allow = wifi_ps_modem_sleep_allowed(s_online, s_prov_mode);
    const wifi_ps_type_t want = allow ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
    const esp_err_t e = esp_wifi_set_ps(want);
    if (e != ESP_OK) {
        APP_LOGW(TAG, "wifi_ps_fail", "want=%d err=%d", (int)want, (int)e);
    }
}

/**
 * WIFI_EVENT_SCAN_DONE：把驱动记录收敛成固定 12 条缓存。
 *
 * 隐私边界就在这里：`wifi_ap_record_t` 只在本函数栈/临时堆上存在，
 * 只拷 ssid / rssi / authmode 三个字段；BSSID 一个字节都不进缓存、不进日志。
 * 临时缓冲按**截断后的条数**分配（最多 12 条 ≈ 1.2KB 内部 RAM 瞬时），
 * 取完立即 free，不做永久增长。
 */
static void scan_cache_store(void)
{
    uint16_t num = 0;
    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || num == 0U) {
        (void)esp_wifi_clear_ap_list();
        taskENTER_CRITICAL(&s_scan_mux);
        s_scan_count = 0U;
        s_scan_state = NET_WIFI_SCAN_DONE;
        taskEXIT_CRITICAL(&s_scan_mux);
        APP_LOGI(TAG, "scan_done", "count=0");
        return;
    }

    if (s_scan_ap == NULL) {
        (void)esp_wifi_clear_ap_list();
        taskENTER_CRITICAL(&s_scan_mux);
        s_scan_count = 0U;
        s_scan_state = NET_WIFI_SCAN_FAILED;
        taskEXIT_CRITICAL(&s_scan_mux);
        APP_LOGW(TAG, "scan_cache_missing", "stage=done");
        return;
    }

    const uint16_t want = (num > NET_WIFI_SCAN_MAX) ? (uint16_t)NET_WIFI_SCAN_MAX : num;
    wifi_ap_record_t *recs = heap_caps_calloc(want, sizeof(*recs),
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (recs == NULL) {
        (void)esp_wifi_clear_ap_list();
        taskENTER_CRITICAL(&s_scan_mux);
        s_scan_count = 0U;
        s_scan_state = NET_WIFI_SCAN_FAILED;
        taskEXIT_CRITICAL(&s_scan_mux);
        APP_LOGW(TAG, "scan_buf_fail", "want=%u", (unsigned)want);
        return;
    }

    uint16_t got = want;
    const esp_err_t err = esp_wifi_scan_get_ap_records(&got, recs);
    if (err != ESP_OK) {
        heap_caps_free(recs);
        (void)esp_wifi_clear_ap_list();
        taskENTER_CRITICAL(&s_scan_mux);
        s_scan_count = 0U;
        s_scan_state = NET_WIFI_SCAN_FAILED;
        taskEXIT_CRITICAL(&s_scan_mux);
        APP_LOGW(TAG, "scan_records_fail", "err=%d", (int)err);
        return;
    }

    /* 先归零再填：读侧拿 count 与数组是同一把锁，不会看到半张表。 */
    taskENTER_CRITICAL(&s_scan_mux);
    s_scan_count = 0U;
    taskEXIT_CRITICAL(&s_scan_mux);

    uint8_t n = 0U;
    for (uint16_t i = 0U; i < got && n < NET_WIFI_SCAN_MAX; i++) {
        /* 隐藏网络（空 SSID）不支持手工输入（PRD 明确不做），直接跳过。 */
        if (recs[i].ssid[0] == '\0') {
            continue;
        }
        memcpy(s_scan_ap[n].ssid, recs[i].ssid, sizeof(s_scan_ap[n].ssid));
        s_scan_ap[n].ssid[sizeof(s_scan_ap[n].ssid) - 1] = '\0';
        s_scan_ap[n].rssi = recs[i].rssi;
        s_scan_ap[n].auth = (uint8_t)recs[i].authmode;
        memset(s_scan_ap[n].reserved, 0, sizeof(s_scan_ap[n].reserved));
        n++;
    }
    heap_caps_free(recs);

    /* 按信号强度降序：插入排序对 12 条足够，且不引入 qsort 的比较函数开销。 */
    for (uint8_t i = 1U; i < n; i++) {
        const net_wifi_ap_t key = s_scan_ap[i];
        int16_t j = (int16_t)(i - 1U);
        while (j >= 0 && s_scan_ap[j].rssi < key.rssi) {
            s_scan_ap[j + 1] = s_scan_ap[j];
            j--;
        }
        s_scan_ap[j + 1] = key;
    }

    taskENTER_CRITICAL(&s_scan_mux);
    s_scan_count = n;
    s_scan_state = NET_WIFI_SCAN_DONE;
    taskEXIT_CRITICAL(&s_scan_mux);

    /* 只打数量，不打 SSID/BSSID（A16 口径）。 */
    APP_LOGI(TAG, "scan_done", "count=%u truncated=%d", (unsigned)n, (int)(num > want));
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        /* 只收敛结果，不动 net_up / ever_up / paired，也不发 EV_NET_*。 */
        scan_cache_store();
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /**
         * reason 必须打出来：连不上时用户看到的只是「一直转圈」，而这里的数字能直接
         * 分成三类处置 —— 201(找不到 AP)/205(连上又断)=信号或 SSID 错；
         * 15(4-way 超时)/204=密码错；2/4=认证模式不匹配(开放 vs WPA2)。
         * 没有这个数字，Wi-Fi 问题只能靠猜。
         */
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        const bool was = s_online;
        s_online = false;
        wifi_ps_refresh(); /* 断线：关 modem sleep，没 DTIM 可跟 */
        /* 链路换了：所有槽里的 keep-alive socket 已失效。只递增代际，不在这里
         * 碰别的任务的 client（esp_event 回调里跨任务 close 会踩并发）。 */
        s_link_epoch = http_slot_next_epoch(s_link_epoch);
        /* 必须把运行态写回 false：disp_policy 判「要不要点亮断网角标」读的是
         * app_state.net_up，不是 EV_NET_DOWN 事件。早先只投事件不回写，结果是
         * 掉线后屏幕上一点变化都没有 —— 用户以为网还在，实际所有请求都在超时。 */
        {
            app_state_t st;
            if (app_state_get(&st) == APP_OK && st.net_up) {
                st.net_up = false;
                st.net_connected_at_us = 0;
                (void)app_state_set(&st);
            }
        }
        if (was) {
            app_event_t ev = { .id = EV_NET_DOWN };
            (void)app_event_post(&ev);
            APP_LOGW(TAG, "net_down", "attempt=%u", (unsigned)net_backoff_attempts(&s_reconnect));
        } else {
            APP_LOGW(TAG, "sta_disconnected", "reason=%u rssi=%d",
                     (unsigned)(d != NULL ? d->reason : 0U), (int)(d != NULL ? d->rssi : 0));
            const uint32_t reason = d != NULL ? d->reason : 0U;
            app_event_t wifi_result = {0};
            wifi_result.id = EV_WIFI_CONNECT_RESULT;
            wifi_result.len = 1;
            wifi_result.p.raw[0] = wifi_reason_to_result(reason);
            (void)app_event_post(&wifi_result);
        }
        /* 配网模式下不自动重连：STA 配置刚被清空，重连只会制造无谓的失败日志 */
        if (s_prov_mode) {
            APP_LOGI(TAG, "sta_reconnect_skip", "reason=provisioning");
            return;
        }
        /* 退避与 esp_wifi_connect 交给 net_worker：esp_event 回调里 vTaskDelay
         * 最长 60s 会把 GOT_IP / 配对 / OTA 事件全按住。这里只置标志 + 唤醒。
         * volatile bool 单次读写在 S3 上是原子的，重复通知由计数型通知合并。 */
        s_reconnect_pending = true;
        (void)app_task_notify(APP_TASK_NET);
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ip = (const ip_event_got_ip_t *)data;
        s_online = true;
        wifi_ps_refresh(); /* 拿到 IP：非配网态才开 modem sleep */
        /* 重连拿到新 IP：旧 socket 即使没收到 DISCONNECTED 也不可信 */
        s_link_epoch = http_slot_next_epoch(s_link_epoch);
        /* 已拿到 IP：丢弃可能残留的重连请求，避免刚连上又被打断 */
        s_reconnect_pending = false;
        net_backoff_on_success(&s_reconnect);

        wifi_ap_record_t ap;
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
        }

        app_state_t st;
        if (app_state_get(&st) == APP_OK) {
            if (!st.net_up) {
                st.net_connected_at_us = esp_timer_get_time();
            }
            st.net_up = true;
            /* 记下「本次开机连上过」：断网角标只在这之后才允许点亮，
             * 否则开机那 1~4 秒的「还没连上」会被画成「断网」 */
            st.net_ever_up = true;
            st.rssi = rssi;
            (void)app_state_set(&st);
        }

        app_event_t ev = { .id = EV_NET_UP };
        (void)app_event_post(&ev);

        char ipbuf[16];
        esp_ip4addr_ntoa(&ip->ip_info.ip, ipbuf, sizeof(ipbuf));
        APP_LOGI(TAG, "net_up", "ip=%s rssi=%d", ipbuf, (int)rssi);

        /* 时间同步交给 net_http 任务：sntp 的 sync_wait 会阻塞最多 8s，
         * 在事件循环里等它等于把关联/断开事件全按住 */
        (void)app_task_notify(APP_TASK_NET);
    }
}

/**
 * net_http 任务（表里 core0 / prio8 / 12KB）：只做「不能占着事件循环做的事」。
 *
 * 目前只有 SNTP。为什么必须有这一步：TLS 校验证书要看系统时间，
 * 而设备上电时是 1970 —— 时间不可信时 `exp` 一类的判断全是错的（净效果是
 * 「永不续令牌」）。30s 周期兜底同样重要：通知可能因为重连重复到达，
 * 也可能一次都没来（开机即在线、事件早于任务创建）。
 */
/**
 * 把配网收到的凭据切进 STA：停 httpd → 从 APSTA 退回纯 STA → set_config → connect。
 * 运行在 net 任务，不在 httpd 回调里 —— 回调停掉自己所在的服务器是未定义行为。
 */
static void prov_apply_and_switch(void)
{
    APP_LOGI(TAG, "prov_apply", "ssid_len=%u psk_len=%u",
             (unsigned)strlen(s_prov_creds.ssid), (unsigned)strlen(s_prov_creds.psk));

    s_prov_mode = false; /* 退出配网：放行 STA 重连（新凭据下面会 set） */
    /* 退回纯 STA 时尚未拿到新 IP（s_online=false），PS 保持关；
     * 新 IP 到达时 GOT_IP 会再开。这里刷一次是为了关掉配网期间可能残留的状态。 */
    wifi_ps_refresh();
    prov_http_stop();

    /* 凭据先落 NVS，再切网：中途掉电下次开机仍能用新密码连 */
    if (net_set_wifi(s_prov_creds.ssid, s_prov_creds.psk) != APP_OK) {
        APP_LOGE(TAG, "prov_store_fail", "stage=switch");
        return;
    }

    (void)esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_config_t sta = {0};
    memcpy(sta.sta.ssid, s_prov_creds.ssid, sizeof(sta.sta.ssid) - 1);
    memcpy(sta.sta.password, s_prov_creds.psk, sizeof(sta.sta.password) - 1);
    sta.sta.threshold.authmode =
        (s_prov_creds.psk[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    (void)esp_wifi_set_config(WIFI_IF_STA, &sta);
    (void)esp_wifi_connect();
    APP_LOGI(TAG, "prov_switched", "stage=sta_connect");
}

static void net_worker(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30000));

        /* 配网提交：httpd 回调置标志，这里做真正的切换 */
        if (s_prov_done) {
            s_prov_done = false;
            prov_apply_and_switch();
            continue; /* 切网后这一轮不做时间同步，等 GOT_IP 通知 */
        }

        /* 断线重连：退避在这里等，事件回调保持非阻塞。
         * 等待期间若收到 GOT_IP（手动重连成功或事件重复到达），标志被清掉，
         * 醒来后重新判 s_online 就不会再打一次 connect。 */
        if (s_reconnect_pending && !s_online && !s_prov_mode) {
            s_reconnect_pending = false;
            const uint32_t wait_ms = net_backoff_next_ms(&s_reconnect);
            APP_LOGI(TAG, "net_reconnect_in", "ms=%u", (unsigned)wait_ms);
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
            if (!s_online && !s_prov_mode) {
                (void)esp_wifi_connect();
            }
            continue;
        }
        s_reconnect_pending = false; /* 在线或配网中：丢弃过期请求 */

        if (s_online && !net_time_valid()) {
            (void)net_time_sync();
        } else if (!s_online) {
            /* 断网期间停掉 SNTP：避免它按自己的节奏重试、空耗 UDP 与电源 */
            sntp_stop();
        }
    }
}

app_err_t net_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return APP_ERR_NO_MEM;
        }
    }

    creds_load();
    net_backoff_init(&s_reconnect, 1000, 60000, esp_random());

    /* 开机首屏三态的事实源：只认 NVS 里有没有长期凭据，不认 Wi-Fi。
     * 解绑后 Wi-Fi 会保留，若用 has_wifi 反推就会把「已解绑」显示成「已绑定」。 */
    (void)app_state_set_paired(s_cred.device_id[0] != '\0' &&
                               s_cred.device_secret[0] != '\0');

    if (s_cred.device_id[0] != '\0') {
        APP_LOGI(TAG, "cred_loaded", "has_id=%d has_secret=%d",
                 (int)(s_cred.device_id[0] != '\0'), (int)(s_cred.device_secret[0] != '\0'));
    }

    /* 基址每次开机都打出来。它存在 NVS 里且**永久覆盖**编译期默认值，
     * 一旦是过期地址（换了路由器 / Mac 换了 IP），表现是「设备一切正常但云端永远离线」，
     * 屏上和别的日志里都看不出来 —— 这一行是唯一能一眼定位的入口。 */
    APP_LOGI(TAG, "base_url", "url=%s (source=%s)",
             s_base_url, s_base_url_from_nvs ? "nvs" : "default");

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    if (s_netif == NULL) {
        s_netif = esp_netif_create_default_wifi_sta();
        if (s_netif == NULL) {
            APP_LOGE(TAG, "netif_fail", "stage=sta_create");
            return APP_ERR_WIFI;
        }
    }

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    const esp_err_t err = esp_wifi_init(&wcfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        APP_LOGE(TAG, "wifi_init_fail", "err=%d", (int)err);
        return APP_ERR_WIFI;
    }

    (void)esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL);
    (void)esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL, NULL);

    char ssid[33] = APP_NET_WIFI_SSID_DEFAULT;
    char pass[65] = {0};
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(ssid);
        (void)nvs_get_str(h, NVS_KEY_SSID, ssid, &len);
        len = sizeof(pass);
        (void)nvs_get_str(h, NVS_KEY_PASS, pass, &len);
        nvs_close(h);
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    /* A08：SET 短按要显示的二维码载荷在此一次性生成（nonce 每次开机一换，
     * 服务端按 sn+nonce 做 5min 防重放）。SN 取不到就留空串，屏上不显示。 */
    qr_payload_refresh();
    (void)app_event_subscribe(EV_KEY_ACTION, on_key_action, NULL);

    /* 开机就把缓存置对：配对任务在 net_init 之后立刻启动，它会先读这个标志
     * 决定「要不要把 6 位码键盘放上屏」，晚一拍就会先闪一下键盘再被收回 */
    s_has_wifi = (ssid[0] != '\0');

    /* net 任务无论有无凭据都要建：有凭据时它做时间同步；
     * 无凭据时它承载配网提交后的 AP→STA 切换（回调不能在 httpd 线程停自己）。 */
    const app_err_t terr = app_task_create(APP_TASK_NET, net_worker, NULL);
    if (terr != APP_OK) {
        APP_LOGW(TAG, "net_task_create", "err=%d hint=time_sync_off", (int)terr);
    }

    if (ssid[0] == '\0') {
        /* 没有配网信息：发事件让 UI 引导，SoftAP 由 app_main 调 net_provision_start() 起 */
        APP_LOGW(TAG, "no_wifi_config", "stage=init");
        app_event_t ev = { .id = EV_NET_PROV_NEEDED };
        (void)app_event_post(&ev);
        return APP_ERR_INVALID_STATE;
    }

    wifi_config_t sta = {0};
    memcpy(sta.sta.ssid, ssid, sizeof(sta.sta.ssid) - 1);
    memcpy(sta.sta.password, pass, sizeof(sta.sta.password) - 1);
    sta.sta.threshold.authmode = (pass[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());

    APP_LOGI(TAG, "wifi_started", "ssid_len=%u", (unsigned)strlen(ssid));

    /* 这里**不**起配对任务：配对属于 app_main 的 stage 顺序，见 app_main.c。
     * 放在这里意味着「Wi-Fi 没配好就永远进不了配对页」—— 而「未绑定」才是设备的
     * 第一状态，输 6 位码根本不需要网络，需要网络的只是提交那一步。 */
    return APP_OK;
}

/** httpd 收到合法凭据：只搬字节 + 置标志，不碰 Wi-Fi（切网在 net 任务） */
static bool on_prov_creds(const prov_creds_t *creds, void *user)
{
    (void)user;
    s_prov_creds = *creds;
    s_prov_done = true;

    /* A08：claim_code 只投值事件 + 置标志，不在这里调 net_claim / 不碰 AP→STA 切换。
     * app_pair 订阅后注入既有 pair_flow（与触屏/BLE 同一个状态机），失败降级
     * 6 位码手输时 Wi-Fi 凭据已在 s_prov_creds 里，不会被清掉。 */
    if (creds->claim_code[0] != '\0') {
        app_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.id = EV_NET_CLAIM_CODE;
        ev.len = (uint16_t)strlen(creds->claim_code);
        memcpy(ev.p.raw, creds->claim_code, ev.len);
        (void)app_event_post(&ev);
    }
    (void)app_task_notify(APP_TASK_NET);
    return true;
}

/**
 * MODE 长按 3s：清 Wi-Fi 凭据并重启进 SoftAP 配网。
 *
 * 不复用 EV_NET_PROV_NEEDED：那条是「提示用户去配网」的 UI 事件，开机必然发一次，
 * 在它上面挂清凭据会让每次开机都丢 Wi-Fi。这里只认 EV_KEY_ACTION(MODE, LONG)。
 */
static void on_key_action(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_KEY_ACTION || ev->len < 2U) {
        return;
    }
    if (ev->p.raw[0] != (uint8_t)APP_KEY_MODE || ev->p.raw[1] != (uint8_t)APP_KEY_GESTURE_LONG) {
        return;
    }
    APP_LOGW(TAG, "reprovision_key", "stage=clear_wifi");
    (void)net_clear_wifi();
    esp_restart();
}

/** 生成 SET 短按要显示的绑定二维码载荷：LAPB1|<sn>|<nonce>|<ap_ssid>。 */
static void qr_payload_refresh(void)
{
    const char *sn = net_sn();
    if (sn == NULL || sn[0] == '\0') {
        /* 唯一允许的「不显示」分支：SN 取不到就留空串，绝不编造 */
        (void)app_state_set_qr_payload("");
        APP_LOGW(TAG, "qr_skip", "reason=no_sn");
        return;
    }

    char ap[16];
    prov_ap_ssid(sn, ap, sizeof(ap));

    uint8_t nonce[8];
    for (size_t i = 0; i < sizeof(nonce); i++) {
        nonce[i] = (uint8_t)(esp_random() & 0xFFU);
    }
    static const char hex[] = "0123456789abcdef";
    char nonce_hex[sizeof(nonce) * 2U + 1U];
    for (size_t i = 0; i < sizeof(nonce); i++) {
        nonce_hex[i * 2U] = hex[nonce[i] >> 4];
        nonce_hex[i * 2U + 1U] = hex[nonce[i] & 0x0FU];
    }
    nonce_hex[sizeof(nonce) * 2U] = '\0';

    char payload[96];
    snprintf(payload, sizeof(payload), "LAPB1|%s|%s|%s", sn, nonce_hex, ap);
    (void)app_state_set_qr_payload(payload);
    /* 同一份 nonce 也写进独立字段：BLE INFO 要把它交给手机换归属。
     * 两处写同一个值、但存在两个字段 —— 二维码格式将来可能换（通用小程序码），
     * 而 BLE 绑定通道不能跟着变。 */
    (void)app_state_set_bind_nonce(nonce_hex);
    APP_LOGI(TAG, "qr_ready", "len=%u", (unsigned)strlen(payload));
}

/**
 * BLE 收到的凭据：与 AP 配网走**同一条**切换路径（prov_apply_and_switch）。
 *
 * 为什么不在 BLE 回调里直接连：切网要停 httpd、改 Wi-Fi 模式、connect，
 * 这些必须在 net 任务里做（回调里做会和它自己的状态机抢）。复用同一个标志位，
 * 两条通道就不可能出现「AP 配网能连、蓝牙配网连不上」这种分叉。
 */
app_err_t net_apply_wifi(const char *ssid, const char *psk)
{
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > PROV_SSID_MAX) {
        return APP_ERR_INVALID_ARG;
    }
    const size_t psk_len = (psk == NULL) ? 0U : strlen(psk);
    if (psk_len != 0U && (psk_len < PROV_PSK_MIN || psk_len > PROV_PSK_MAX)) {
        return APP_ERR_INVALID_ARG;
    }

    /* 与 on_prov_creds 竞争：AP 配网与 BLE 配网可能同时到（用户一边连热点一边写蓝牙）。
     * 用互斥量而不是临界区：s_lock 是信号量，临界区会编译不过，也会在持锁时禁中断。 */
    if (s_lock != NULL) {
        (void)xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    memset(&s_prov_creds, 0, sizeof(s_prov_creds));
    snprintf(s_prov_creds.ssid, sizeof(s_prov_creds.ssid), "%s", ssid);
    snprintf(s_prov_creds.psk, sizeof(s_prov_creds.psk), "%s", (psk != NULL) ? psk : "");
    if (s_lock != NULL) {
        (void)xSemaphoreGive(s_lock);
    }

    s_prov_done = true;
    (void)app_task_notify(APP_TASK_NET);
    /* 日志名不再带 _ble：V1.9 起覆盖页/扫码/SoftAP 都走同一条 net_apply_wifi()，
     * 「只受理、不宣称成功」语义不变（结果由 STA_DISCONNECTED / GOT_IP 决定）。 */
    APP_LOGI(TAG, "wifi_apply", "ssid_len=%u psk_len=%u",
             (unsigned)strlen(ssid), (unsigned)psk_len);
    return APP_OK;
}

/* ---------------------------------------------------------- V1.9 T35 扫描 */

app_err_t net_wifi_scan_start(void)
{
    /* SoftAP 配网期间不扫：APSTA 下扫描会让热点短暂停 beacon，
     * 正在用手机连热点的人会看到「忽然断开」。 */
    if (s_prov_mode) {
        APP_LOGW(TAG, "scan_reject", "reason=provisioning");
        return APP_ERR_INVALID_STATE;
    }

    /* 固定缓存一次性进 PSRAM：12×40B=480B，不随扫描次数增长。
     * 内部 RAM 只留指针/计数，避免挤占语音与 photo 的连续栈。 */
    if (s_scan_ap == NULL) {
        s_scan_ap = heap_caps_calloc(NET_WIFI_SCAN_MAX, sizeof(net_wifi_ap_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_scan_ap == NULL) {
            APP_LOGW(TAG, "scan_cache_alloc_fail", "bytes=%u",
                     (unsigned)(NET_WIFI_SCAN_MAX * sizeof(net_wifi_ap_t)));
            return APP_ERR_NO_MEM;
        }
    }

    taskENTER_CRITICAL(&s_scan_mux);
    if (s_scan_state == NET_WIFI_SCAN_RUNNING) {
        taskEXIT_CRITICAL(&s_scan_mux);
        return APP_ERR_BUSY;
    }
    s_scan_count = 0U;
    s_scan_state = NET_WIFI_SCAN_RUNNING;
    taskEXIT_CRITICAL(&s_scan_mux);

    /* async=true：受理即返回，结果由 WIFI_EVENT_SCAN_DONE 落缓存。
     * 与 net_apply_wifi() 的「只受理、不宣称成功」同一语义。 */
    const esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err != ESP_OK) {
        taskENTER_CRITICAL(&s_scan_mux);
        s_scan_state = NET_WIFI_SCAN_FAILED;
        taskEXIT_CRITICAL(&s_scan_mux);
        APP_LOGW(TAG, "scan_start_fail", "err=%d", (int)err);
        return APP_ERR_WIFI;
    }
    APP_LOGI(TAG, "scan_start", "mode=async");
    return APP_OK;
}

net_wifi_scan_state_t net_wifi_scan_state(void)
{
    taskENTER_CRITICAL(&s_scan_mux);
    const net_wifi_scan_state_t st = s_scan_state;
    taskEXIT_CRITICAL(&s_scan_mux);
    return st;
}

uint8_t net_wifi_scan_count(void)
{
    taskENTER_CRITICAL(&s_scan_mux);
    const uint8_t n = s_scan_count;
    taskEXIT_CRITICAL(&s_scan_mux);
    return n;
}

uint8_t net_wifi_scan_copy(net_wifi_ap_t *out, uint8_t cap)
{
    if (out == NULL || cap == 0U) {
        return 0U;
    }
    taskENTER_CRITICAL(&s_scan_mux);
    uint8_t n = (s_scan_ap != NULL) ? s_scan_count : 0U;
    if (n > cap) {
        n = cap;
    }
    if (n > 0U) {
        memcpy(out, s_scan_ap, (size_t)n * sizeof(s_scan_ap[0]));
    }
    taskEXIT_CRITICAL(&s_scan_mux);
    return n;
}

app_err_t net_provision_start(void)
{
    /* 已有配网凭据就不进配网模式，避免用户清了 NVS 之外的方式误触发 */
    net_status_t st;
    if (net_status(&st) == APP_OK && st.has_wifi) {
        APP_LOGI(TAG, "prov_skip", "reason=has_wifi");
        return APP_OK;
    }

    s_prov_mode = true;
    wifi_ps_refresh(); /* 进配网：SoftAP 要持续 beacon，关掉 STA 侧 modem sleep */

    static esp_netif_t *s_ap_netif;
    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if (s_ap_netif == NULL) {
            APP_LOGE(TAG, "prov_ap_netif_fail", "stage=init");
            return APP_ERR_WIFI;
        }
    }

    /* 清掉驱动层的旧 STA 配置：Wi-Fi 驱动把凭据存在自己的 NVS（config NVS flash:
     * enabled），net_clear_wifi 只清了 app_net 的 key。不清这里，设备一边显示
     * "请配网"、一边用旧密码自动连着网，用户会以为配网没生效。 */
    (void)esp_wifi_disconnect();
    wifi_config_t empty_sta = {0};
    (void)esp_wifi_set_config(WIFI_IF_STA, &empty_sta);

    /* APSTA：STA 侧保持未连接，AP 侧给手机连。配网成功后 prov_apply_and_switch
     * 会退回纯 STA。不直接 WIFI_MODE_AP 是为了让 on_wifi_event 的 STA 处理器
     * 保持注册、配置切换后能立刻 connect。 */
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
        APP_LOGE(TAG, "prov_mode_fail", "stage=apsta");
        return APP_ERR_WIFI;
    }

    wifi_config_t ap = {0};
    char ap_ssid[16];
    prov_ap_ssid(net_sn(), ap_ssid, sizeof(ap_ssid));
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "相册-%s", ap_ssid);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s", (char *)ap.ap.ssid);
    ap.ap.channel = 1;
    ap.ap.ssid_len = (uint8_t)strlen((char *)ap.ap.ssid);
    ap.ap.max_connection = 2;
    ap.ap.beacon_interval = 100;
    if (esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK || esp_wifi_start() != ESP_OK) {
        APP_LOGE(TAG, "prov_ap_start_fail", "stage=ap");
        return APP_ERR_WIFI;
    }

    const app_err_t err = prov_http_start(on_prov_creds, NULL);
    if (err != APP_OK) {
        APP_LOGE(TAG, "prov_http_fail", "err=%d", (int)err);
        return err;
    }

    /* 屏幕文案切到配网引导：把 AP 名塞进 20B 值事件载荷（"相册-XXXX" UTF-8 = 11B），
     * ui_model 禁止依赖 app_net，只能靠事件拿到热点名 —— 这是分层红线下的唯一通道。 */
    app_event_t ev = { .id = EV_NET_PROV_NEEDED };
    const char *apname = (const char *)ap.ap.ssid;
    const size_t apname_len = strlen(apname) + 1; /* 含 NUL */
    ev.len = (uint16_t)((apname_len <= APP_EVENT_PAYLOAD_BYTES) ? apname_len : APP_EVENT_PAYLOAD_BYTES);
    memcpy(ev.p.raw, apname, ev.len);
    ev.p.raw[APP_EVENT_PAYLOAD_BYTES - 1] = '\0'; /* 极端情况也保证是合法 C 串 */
    (void)app_event_post(&ev);

    APP_LOGI(TAG, "prov_ready", "ssid=%s http=80", apname);
    return APP_OK;
}

bool net_is_online(void)
{
    return s_online;
}

bool net_has_wifi(void)
{
    return s_has_wifi;
}

bool net_time_valid(void)
{
    const time_t now = time(NULL);
    struct tm t;
    if (localtime_r(&now, &t) == NULL) {
        return false;
    }
    /* 早于 2024 年就认为没同步过；比这更早的时间只可能是 RTC 默认值 */
    return (t.tm_year + 1900) >= 2024;
}

const char *net_base_url(void)
{
    return s_base_url;
}

app_err_t net_set_base_url(const char *url)
{
    if (url == NULL || url[0] == '\0' || strlen(url) >= sizeof(s_base_url)) {
        return APP_ERR_INVALID_ARG;
    }
    /* 必须带 scheme：esp_http_client 不会替我们补，缺了就是连不上，而错地址一旦落 NVS
     * 就永久压住编译期默认值，只能再接串口改回来 —— 于是在唯一的入口挡住。
     * 这条校验同时约束控制台 `url` 与 BLE 凭据第三段（两条路都走这里）。 */
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        return APP_ERR_INVALID_ARG;
    }
    memcpy(s_base_url, url, strlen(url) + 1);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_str(h, NVS_KEY_BASE_URL, s_base_url);
        (void)nvs_commit(h);
        nvs_close(h);
    }
    s_base_url_from_nvs = true;
    return APP_OK;
}

app_err_t net_set_wifi(const char *ssid, const char *psk)
{
    if (ssid == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    const size_t ssid_len = strlen(ssid);
    const size_t psk_len = (psk == NULL) ? 0U : strlen(psk);
    if (ssid_len == 0U || ssid_len > 32U) {
        return APP_ERR_INVALID_ARG;
    }
    /* WPA2-PSK 的合法长度；空密码表示开放网络（家里给老人用的热点确实可能不加密） */
    if (psk_len != 0U && (psk_len < 8U || psk_len > 63U)) {
        return APP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return APP_ERR_IO;
    }
    esp_err_t err = nvs_set_str(h, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY_PASS, (psk == NULL) ? "" : psk);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        APP_LOGE(TAG, "wifi_store_fail", "err=%d", (int)err);
        return APP_ERR_IO;
    }
    s_has_wifi = true; /* 配网完成：配对任务下一次轮询就会把键盘页放出来 */
    APP_LOGI(TAG, "wifi_stored", "ssid_len=%u psk_len=%u",
             (unsigned)ssid_len, (unsigned)psk_len);
    return APP_OK;
}

app_err_t net_clear_wifi(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return APP_ERR_IO;
    }
    esp_err_t err = nvs_erase_key(h, NVS_KEY_SSID);
    if (err == ESP_OK) {
        err = nvs_erase_key(h, NVS_KEY_PASS);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        s_has_wifi = false; /* 凭据没了：键盘页立刻失去意义（提交必失败） */
    }
    APP_LOGI(TAG, "wifi_cleared", "err=%d", (int)err);
    return (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) ? APP_OK : APP_ERR_IO;
}

app_err_t net_clear_credentials(void)
{
    if (s_lock != NULL) {
        (void)xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    memset(&s_cred, 0, sizeof(s_cred));

    app_err_t out = APP_OK;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_erase_key(h, NVS_KEY_DEV_ID);
        (void)nvs_erase_key(h, NVS_KEY_DEV_SEC);
        (void)nvs_erase_key(h, NVS_KEY_DEV_TOKEN);
        (void)nvs_erase_key(h, NVS_KEY_TOKEN_EXP);
        if (nvs_commit(h) != ESP_OK) {
            out = APP_ERR_IO;
        }
        nvs_close(h);
    } else {
        out = APP_ERR_IO;
    }
    /* 只有 NVS 真的清成功才翻快照：清失败时设备仍持有有效凭据，
     * 若照翻会把已绑定设备显示成未绑定，用户按 SET 扫自己的码去绑别人。 */
    if (out == APP_OK) {
        (void)app_state_set_paired(false);
    }
    if (s_lock != NULL) {
        (void)xSemaphoreGive(s_lock);
    }

    APP_LOGW(TAG, "creds_cleared", "err=%d", (int)out);
    return out;
}

app_err_t net_status(net_status_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    out->online    = s_online;
    out->time_valid = net_time_valid();
    out->prov_active = prov_http_running();
    snprintf(out->ap_ssid, sizeof(out->ap_ssid), "%s", s_ap_ssid);
    memcpy(out->base_url, s_base_url, sizeof(out->base_url));
    snprintf(out->device_id, sizeof(out->device_id), "%s", s_cred.device_id);
    out->paired = (s_cred.device_id[0] != '\0');

    if (s_lock != NULL) {
        (void)xSemaphoreTake(s_lock, portMAX_DELAY);
        memcpy(out->device_id, s_cred.device_id, sizeof(out->device_id));
        out->paired = (s_cred.device_id[0] != '\0' && s_cred.device_secret[0] != '\0');
        (void)xSemaphoreGive(s_lock);
    }

    snprintf(out->sn, sizeof(out->sn), "%s", net_sn());

    /* Wi-Fi 侧：NVS 里的 SSID 与实时 RSSI/IP 分开取，未 init 时也不崩 */
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char ssid[33] = {0};
        size_t len = sizeof(ssid);
        if (nvs_get_str(h, NVS_KEY_SSID, ssid, &len) == ESP_OK && ssid[0] != '\0') {
            out->has_wifi = true;
        }
        nvs_close(h);
    }

    if (s_online) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            out->rssi = ap.rssi;
        }
        if (s_netif != NULL) {
            esp_netif_ip_info_t ip;
            if (esp_netif_get_ip_info(s_netif, &ip) == ESP_OK) {
                esp_ip4addr_ntoa(&ip.ip, out->ip, sizeof(out->ip));
            }
        }
    }
    return APP_OK;
}

const char *net_device_id(void)
{
    return s_cred.device_id;
}

static char s_sn[20];

const char *net_sn(void)
{
    if (s_sn[0] != '\0') {
        return s_sn;
    }
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        /* 取不到就返回空串：绝不编一个，SN 漂移会在服务端堆出一排孤儿设备 */
        APP_LOGE(TAG, "sn_mac_fail", "stage=efuse");
        return "";
    }
    snprintf(s_sn, sizeof(s_sn), "SN-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return s_sn;
}

bool net_is_paired(void)
{
    return s_cred.device_id[0] != '\0' && s_cred.device_secret[0] != '\0';
}

app_err_t net_set_credentials(const char *device_id, const char *device_secret)
{
    if (device_id == NULL || device_secret == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    if (strlen(device_id) >= sizeof(s_cred.device_id) ||
        strlen(device_secret) >= sizeof(s_cred.device_secret)) {
        return APP_ERR_INVALID_ARG;
    }

    memcpy(s_cred.device_id, device_id, strlen(device_id) + 1);
    memcpy(s_cred.device_secret, device_secret, strlen(device_secret) + 1);
    s_cred.token[0] = '\0';
    s_cred.token_exp_s = 0;
    creds_store();
    /* claim 与扫码绑定两条路都从这里落凭据；同步翻转快照，SET 短按随即失效。 */
    (void)app_state_set_paired(true);

    APP_LOGI(TAG, "cred_saved", "id_len=%u", (unsigned)strlen(device_id));
    return APP_OK;
}

void net_invalidate_token(void)
{
    if (s_lock == NULL) {
        s_cred.token[0] = '\0';
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        s_cred.token[0] = '\0'; /* 拿不到锁也要失效：用坏令牌比竞争更严重 */
        return;
    }
    s_cred.token[0] = '\0';
    s_cred.token_exp_s = 0;
    creds_store();
    (void)xSemaphoreGive(s_lock);
}

static bool token_fresh(void)
{
    if (s_cred.token[0] == '\0') {
        return false;
    }
    if (s_cred.token_exp_s == 0) {
        return true; /* 没记录过期：先用手上的，靠 401 兜底 */
    }
    if (!net_time_valid()) {
        return true; /* 时间不可信时算不出剩余寿命，不做乐观假设也不做悲观失效 */
    }
    return (s_cred.token_exp_s - (int64_t)time(NULL)) > APP_NET_TOKEN_REFRESH_AHEAD_S;
}

static app_err_t http_request_once(const app_http_req_t *req, app_http_resp_t *resp);

/** 用长期凭据换令牌。刻意不走 net_request_retry：避免与 AUTH 重试递归 */
static app_err_t rotate_token(void)
{
    if (s_cred.device_id[0] == '\0' || s_cred.device_secret[0] == '\0') {
        APP_LOGW(TAG, "rotate_no_cred", "stage=token");
        return APP_ERR_AUTH;
    }

    char body[APP_NET_ID_MAX + APP_NET_SECRET_MAX + 64];
    const int n = snprintf(body, sizeof(body), "{\"device_id\":\"%s\",\"secret\":\"%s\"}",
                           s_cred.device_id, s_cred.device_secret);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        return APP_ERR_INVALID_ARG;
    }

    char url[URL_MAX];
    snprintf(url, sizeof(url), "%s/v1/devices/token", s_base_url);

    app_http_req_t rq = {
        .method = "POST",
        .url = url,
        .content_type = "application/json",
        .body = (const uint8_t *)body,
        .body_len = (size_t)n,
    };

    app_http_resp_t rs = {0};
    const app_err_t err = http_request_once(&rq, &rs);
    if (err != APP_OK) {
        s_rotate_fail++;
        APP_LOGW(TAG, "rotate_transport_fail", "err=%d fails=%u", (int)err, (unsigned)s_rotate_fail);
        http_resp_free(&rs);
        return err;
    }

    app_err_t out = APP_ERR_HTTP;
    if (rs.status == 200) {
        char tok[APP_NET_TOKEN_MAX];
        uint64_t ttl = 0;
        if (app_json_get_str((const char *)rs.buf, rs.len, "token", tok, sizeof(tok), NULL) == APP_OK &&
            app_json_get_u64((const char *)rs.buf, rs.len, "expires_in", &ttl) == APP_OK) {
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) == pdTRUE) {
                memcpy(s_cred.token, tok, sizeof(s_cred.token));
                s_cred.token[sizeof(s_cred.token) - 1] = '\0';
                s_cred.token_exp_s = net_time_valid() ? (int64_t)time(NULL) + (int64_t)ttl : 0;
                creds_store();
                (void)xSemaphoreGive(s_lock);
            }
            s_rotate_fail = 0;
            APP_LOGI(TAG, "token_rotated", "ttl=%u", (unsigned)ttl);
            out = APP_OK;
        } else {
            APP_LOGE(TAG, "rotate_parse_fail", "len=%u", (unsigned)rs.len);
            out = APP_ERR_PARSE;
        }
    } else if (rs.status == 401 || rs.status == 403) {
        /* 凭据被作废（解绑）：报 AUTH，让上层进入"需重新配对"，而不是每 5 分钟重试一次 */
        s_rotate_fail++;
        APP_LOGE(TAG, "cred_revoked", "status=%d", rs.status);
        out = APP_ERR_AUTH;
    } else {
        s_rotate_fail++;
        APP_LOGW(TAG, "rotate_status", "status=%d", rs.status);
        out = APP_ERR_HTTP;
    }

    http_resp_free(&rs);
    return out;
}

app_err_t net_ensure_token(void)
{
    if (s_lock == NULL) {
        return APP_ERR_INVALID_STATE;
    }

    if (token_fresh()) {
        return APP_OK;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return APP_ERR_BUSY;
    }
    /* 双检：等锁期间别人可能已经换好了 */
    const bool now_fresh = token_fresh();
    (void)xSemaphoreGive(s_lock);

    return now_fresh ? APP_OK : rotate_token();
}

/**
 * 锁内拷贝当前令牌快照；刻意不调用 net_ensure_token()：
 * 「取一份密码」不该隐式变成一次阻塞数秒的 HTTP 续期。调用方先显式确保有票。
 * 空 token 返回 APP_ERR_AUTH，让 MQTT 客户端把「没票」当成正常的退避重试条件。
 */
app_err_t net_token_copy(char *out, size_t cap)
{
    if (out == NULL || cap == 0U) {
        return APP_ERR_INVALID_ARG;
    }
    if (s_lock == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return APP_ERR_BUSY;
    }

    app_err_t out_err;
    if (s_cred.token[0] == '\0') {
        out_err = APP_ERR_AUTH;
    } else {
        const size_t len = strlen(s_cred.token);
        if (len >= cap) {
            out_err = APP_ERR_NO_MEM;
        } else {
            memcpy(out, s_cred.token, len + 1U);
            out_err = APP_OK;
        }
    }

    (void)xSemaphoreGive(s_lock);
    return out_err;
}

/* --------------------------------------------------------------- 配对 */

app_err_t net_claim(const char *code, const char *name, pair_result_t *out_result)
{
    if (out_result != NULL) {
        *out_result = PAIR_RESULT_NET; /* 保守默认：任何提前返回都不该被当成成功 */
    }
    if (code == NULL || strlen(code) != PAIR_CODE_LEN) {
        return APP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < PAIR_CODE_LEN; i++) {
        if (code[i] < '0' || code[i] > '9') {
            return APP_ERR_INVALID_ARG; /* 服务端码就是 6 位数字，别的字符一定是状态机有 bug */
        }
    }

    const char *sn = net_sn();
    if (sn[0] == '\0') {
        return APP_ERR_INVALID_STATE;
    }

    /* name 直接拼进 JSON：去掉引号、反斜杠与控制字符，避免拼出非法报文 */
    char nm[33];
    size_t nlen = 0;
    const char *src = (name != NULL && name[0] != '\0') ? name : "相框";
    for (const char *p = src; *p != '\0' && nlen + 1U < sizeof(nm); p++) {
        const unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\' || c < 0x20) {
            continue;
        }
        nm[nlen++] = (char)c;
    }
    nm[nlen] = '\0';

    char body[192];
    const int bn = snprintf(body, sizeof(body),
                            "{\"code\":\"%s\",\"sn\":\"%s\",\"fw\":\"%s\",\"name\":\"%s\"}",
                            code, sn, esp_app_get_description()->version, nm);
    if (bn <= 0 || (size_t)bn >= sizeof(body)) {
        return APP_ERR_INVALID_ARG;
    }

    char url[URL_MAX];
    snprintf(url, sizeof(url), "%s/v1/devices/claim", s_base_url);

    /* 匿名接口：不带 Authorization。带上了反而会被当作设备令牌校验而拒 */
    app_http_req_t rq = {
        .method = "POST",
        .url = url,
        .content_type = "application/json",
        .body = (const uint8_t *)body,
        .body_len = (size_t)bn,
        .timeout_ms = APP_NET_DEFAULT_TIMEOUT_MS,
    };

    app_http_resp_t rs = {0};
    const app_err_t err = http_request_once(&rq, &rs);
    if (err != APP_OK) {
        APP_LOGW(TAG, "claim_transport_fail", "err=%d", (int)err);
        http_resp_free(&rs);
        return err; /* *out_result 保持 NET */
    }

    char did[APP_NET_ID_MAX] = {0};
    char secret[APP_NET_SECRET_MAX] = {0};
    /* 分类规则抽在 pair_flow 里，host 上直接拿真实后端字节验证（t_pair_claim） */
    pair_result_t res = pair_parse_claim(rs.status, (const char *)rs.buf, rs.len,
                                         did, sizeof(did), secret, sizeof(secret));

    app_err_t out;
    switch (res) {
    case PAIR_RESULT_OK:
        /* 响应里的 token 刻意不存：凭据是长期事实，令牌是短期缓存。
         * 让 net_ensure_token() 用同一套逻辑换一次，比为"省一个往返"多养一条
         * 令牌生命周期分支划算得多（配对一辈子只做几次）。 */
        if (net_set_credentials(did, secret) != APP_OK) {
            APP_LOGE(TAG, "claim_store_fail", "id_len=%u", (unsigned)strlen(did));
            res = PAIR_RESULT_MALFORMED;
            out = APP_ERR_INVALID_ARG;
        } else {
            APP_LOGI(TAG, "paired", "sn=%s", sn);
            out = APP_OK;
        }
        break;

    case PAIR_RESULT_CODE_NOT_FOUND:
        out = APP_ERR_NOT_FOUND;
        break;

    case PAIR_RESULT_CODE_USED:
    case PAIR_RESULT_CODE_EXPIRED:
        out = APP_ERR_INVALID_STATE;
        break;

    case PAIR_RESULT_RATE_LIMITED:
    case PAIR_RESULT_NET:
        out = APP_ERR_HTTP;
        break;

    case PAIR_RESULT_MALFORMED:
    default:
        out = APP_ERR_PARSE;
        break;
    }

    if (res != PAIR_RESULT_OK) {
        char ecode[40] = {0};
        if (rs.buf != NULL) {
            (void)app_json_get_str((const char *)rs.buf, rs.len, "code", ecode, sizeof(ecode), NULL);
        }
        APP_LOGW(TAG, "claim_rejected", "status=%d code=%s res=%d", rs.status, ecode, (int)res);
    }

    if (out_result != NULL) {
        *out_result = res;
    }
    http_resp_free(&rs);
    return out;
}

app_err_t net_self_unbind(void)
{
    if (!net_is_paired()) {
        return APP_ERR_INVALID_STATE; /* 没绑过就没有可解除的东西 */
    }
    if (!s_online) {
        /* 离线时不必等 TCP 超时：解绑本身必须能在没网时完成，
         * 这里只是「顺手让服务端也知道一声」的尽力而为 */
        APP_LOGW(TAG, "self_unbind", "skip=offline");
        return APP_ERR_INVALID_STATE;
    }

    char url[URL_MAX];
    snprintf(url, sizeof(url), "%s/v1/devices/self-unbind", s_base_url);

    /* 空对象而不是空 body：后端 reqString 之类的解析器拿到空 body 会 400，
     * 而 400 会被误当成「服务端拒绝解绑」记进日志，掩盖真实原因（通常是没网） */
    static const char kEmptyJson[] = "{}";
    app_http_req_t rq = {
        .method = "POST",
        .url = url,
        .auth_scheme = "Device",
        .content_type = "application/json",
        .body = (const uint8_t *)kEmptyJson,
        .body_len = sizeof(kEmptyJson) - 1U,
        .timeout_ms = 3000, /* 用户正在等重启，不能等满默认超时 */
    };

    app_http_resp_t rs = {0};
    const app_err_t err = http_request_once(&rq, &rs);
    APP_LOGI(TAG, "self_unbind", "err=%d status=%d", (int)err, rs.status);
    http_resp_free(&rs);
    return err;
}


/* --------------------------------------------------------------- HTTP */

static esp_http_client_method_t to_method(const char *m)
{
    if (m != NULL && strcmp(m, "POST") == 0) {
        return HTTP_METHOD_POST;
    }
    if (m != NULL && strcmp(m, "PUT") == 0) {
        return HTTP_METHOD_PUT;
    }
    return HTTP_METHOD_GET;
}

void http_resp_free(app_http_resp_t *resp)
{
    if (resp == NULL) {
        return;
    }
    if (resp->buf != NULL) {
        heap_caps_free(resp->buf);
    }
    resp->buf = NULL;
    resp->len = 0;
    resp->status = -1;
}

/**
 * 只在 HTTP_EVENT_ON_HEADER 里置位：服务端发了 Connection: close 时，
 * 这条连接读完必须 close() 把状态机打回 INIT，下一条请求才不会往死 socket 写。
 * user_data 每次请求前重新指向栈上的 server_close，槽复用时也不会留悬空指针。
 */
static esp_err_t http_slot_event_cb(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->user_data != NULL &&
        http_header_is_connection_close(evt->header_key, evt->header_value)) {
        *(bool *)evt->user_data = true;
    }
    return ESP_OK;
}

/** 单次请求；只要拿到了 HTTP 响应就返回 APP_OK（4xx/5xx 由调用方判） */
static app_err_t http_request_once(const app_http_req_t *req, app_http_resp_t *resp)
{
    if (req == NULL || req->url == NULL || resp == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    if (!s_online) {
        return APP_ERR_OFFLINE;
    }

    memset(resp, 0, sizeof(*resp));
    resp->status = -1;

    char auth[APP_NET_TOKEN_MAX + 8];
    const bool need_auth = (req->auth_scheme != NULL) && (strcmp(req->auth_scheme, "Device") == 0);
    if (need_auth) {
        /* 刻意在建连之前：rotate_token() 递归进 http_request_once() 时，内层
         * 会先完整结束，外层才开始占槽，不会出现同任务双重占用同一 client。 */
        const app_err_t err = net_ensure_token();
        if (err != APP_OK) {
            return err;
        }
        snprintf(auth, sizeof(auth), "Device %s", s_cred.token);
    }

    char authority[128];
    if (!http_url_authority(req->url, authority, sizeof(authority))) {
        APP_LOGW(TAG, "bad_url", "len=%u", (unsigned)strlen(req->url));
        return APP_ERR_INVALID_ARG;
    }
    const int timeout_ms = req->timeout_ms ? (int)req->timeout_ms : (int)APP_NET_DEFAULT_TIMEOUT_MS;

    /* 快照、选槽、占槽必须在同一段临界区：两个任务同时首请求时，若快照在
     * 临界区外取，两边都会看到「全空」而抢到同一个槽。http_slot_plan 是纯逻辑，
     * 不阻塞、不分配，临界区内调用安全。 */
    const void *self = xTaskGetCurrentTaskHandle();
    http_slot_plan_t plan;
    taskENTER_CRITICAL(&s_slot_mux);
    {
        http_slot_view_t view;
        view.owner = self;
        view.link_epoch = s_link_epoch;
        view.req_host = authority;
        for (size_t i = 0; i < HTTP_SLOT_MAX; i++) {
            view.slot_owner[i] = s_slot_owner[i];
            view.slot_host[i] = (s_slot_host[i][0] != '\0') ? s_slot_host[i] : NULL;
            view.slot_epoch[i] = s_slot_epoch[i];
            view.slot_has_client[i] = (s_http_cli[i] != NULL);
        }
        http_slot_plan(&view, &plan);
        if (plan.index >= 0 && plan.action == HTTP_SLOT_FRESH) {
            s_slot_owner[plan.index] = self; /* 原子占槽 */
        }
    }
    taskEXIT_CRITICAL(&s_slot_mux);

    /* host/epoch 只在「本槽 owner == 自己」时被 http_slot_plan 读取；别的任务
     * 即使读到半截字符串也不会拿它做判断，所以在临界区外写是安全的。 */

    const int idx = plan.index;
    const bool ephemeral = (idx < 0); /* 槽满：一次性 client，正确性优先 */
    esp_http_client_handle_t cli = NULL;
    bool server_close = false;
    app_err_t out = APP_ERR_HTTP;
    uint8_t *buf = NULL;

    if (ephemeral || plan.action == HTTP_SLOT_FRESH) {
        esp_http_client_config_t cfg = {
            .url = req->url,
            .method = to_method(req->method),
            .timeout_ms = timeout_ms,
            .buffer_size = 2048,
            .buffer_size_tx = 1024,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .keep_alive_enable = true,
            .event_handler = http_slot_event_cb,
            .user_data = &server_close,
        };
        cli = esp_http_client_init(&cfg);
        if (cli == NULL) {
            if (!ephemeral) {
                taskENTER_CRITICAL(&s_slot_mux);
                s_slot_owner[idx] = NULL; /* init 失败，把槽还回去 */
                taskEXIT_CRITICAL(&s_slot_mux);
            }
            return APP_ERR_NO_MEM;
        }
        if (!ephemeral) {
            s_http_cli[idx] = cli;
            s_slot_epoch[idx] = s_link_epoch;
            snprintf(s_slot_host[idx], sizeof(s_slot_host[0]), "%s", authority);
        }
    } else {
        cli = s_http_cli[idx];
        if (cli == NULL) {
            return APP_ERR_INVALID_STATE; /* 判据说有 client，实际没有：只可能是并发破坏 */
        }
        (void)esp_http_client_set_user_data(cli, &server_close);
        if (plan.action == HTTP_SLOT_REOPEN) {
            /* Wi-Fi 换链路或换 host：只关传输层，handle 与缓冲继续复用。
             * 不在这里 cleanup，避免跨任务释放别人正在用的资源。 */
            (void)esp_http_client_close(cli);
            s_slot_epoch[idx] = s_link_epoch;
            snprintf(s_slot_host[idx], sizeof(s_slot_host[0]), "%s", authority);
        }
    }

    /* 复用 handle 时逐请求复位全部可变状态，缺一项就会串到下一条：
     * prepare() 不清响应缓存、不清请求头，Host 由 set_url 按 authority 重写。 */
    (void)esp_http_client_clear_response_buffer(cli);
    if (esp_http_client_set_url(cli, req->url) != ESP_OK) {
        out = APP_ERR_HTTP;
        goto done;
    }
    (void)esp_http_client_set_method(cli, to_method(req->method));
    (void)esp_http_client_set_timeout_ms(cli, timeout_ms);
    {
        size_t nh = 0;
        const char *const *hdrs = http_slot_volatile_headers(&nh);
        for (size_t i = 0; i < nh; i++) {
            (void)esp_http_client_delete_header(cli, hdrs[i]);
        }
    }

    (void)esp_http_client_set_header(cli, "Accept", "application/json");
    (void)esp_http_client_set_header(cli, "User-Agent", "papillon-fw/0.1");
    if (need_auth) {
        (void)esp_http_client_set_header(cli, "Authorization", auth);
    }
    if (req->idem_key != NULL) {
        (void)esp_http_client_set_header(cli, "Idempotency-Key", req->idem_key);
    }
    if (req->content_type != NULL) {
        (void)esp_http_client_set_header(cli, "Content-Type", req->content_type);
    }
    if (req->range != NULL) {
        (void)esp_http_client_set_header(cli, "Range", req->range);
    }
    if (req->header_name != NULL && req->header_value != NULL) {
        (void)esp_http_client_set_header(cli, req->header_name, req->header_value);
    }

    if (esp_http_client_open(cli, (int)req->body_len) != ESP_OK) {
        /* 必须带上目标 URL：2026-12-10 真机就是「NVS 里 base_url 还是旧 Mac IP」，
         * 老日志只有 body 长度，看不出到底在连谁，白查一小时。 */
        APP_LOGW(TAG, "open_fail", "len=%u url=%s", (unsigned)req->body_len, req->url);
        goto done;
    }

    if (req->body_len > 0 && req->body != NULL) {
        size_t off = 0;
        while (off < req->body_len) {
            const int w = esp_http_client_write(cli, (const char *)req->body + off, (int)(req->body_len - off));
            if (w <= 0) {
                APP_LOGW(TAG, "write_fail", "off=%u", (unsigned)off);
                goto done;
            }
            off += (size_t)w;
        }
    }

    /* content_length 在 chunked 响应下是 -1，不能当成失败：按未知长度读到底即可。
     * 真正的失败由下面的读循环和 is_complete 判据暴露。 */
    const int64_t content_len = esp_http_client_fetch_headers(cli);

    /* 状态码在读完 body 之前就记下来：body 太大（对方忽略了 Range，回了整份镜像）
     * 会在下面以 NO_MEM 失败，但调用方仍需要知道"它回的是 200 而不是 206" ——
     * 这正是 OTA 判断「Range 被忽略、已写内容作废」的唯一依据。 */
    resp->status = esp_http_client_get_status_code(cli);

    size_t cap = 4096;
    if (content_len > 0 && (uint64_t)content_len + 1U > cap && (uint64_t)content_len + 1U <= APP_NET_RESP_MAX) {
        cap = (size_t)content_len + 1U;
    }
    buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        out = APP_ERR_NO_MEM;
        goto done;
    }

    for (;;) {
        if (resp->len == cap) {
            if (cap >= APP_NET_RESP_MAX) {
                APP_LOGE(TAG, "resp_too_large", "cap=%u", (unsigned)cap);
                out = APP_ERR_NO_MEM;
                goto done;
            }
            size_t next = cap * 2U;
            if (next > APP_NET_RESP_MAX) {
                next = APP_NET_RESP_MAX;
            }
            uint8_t *grown = heap_caps_realloc(buf, next, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (grown == NULL) {
                out = APP_ERR_NO_MEM;
                goto done;
            }
            buf = grown;
            cap = next;
        }

        const int r = esp_http_client_read(cli, (char *)buf + resp->len, (int)(cap - resp->len));
        if (r < 0) {
            APP_LOGW(TAG, "read_fail", "got=%u", (unsigned)resp->len);
            goto done;
        }
        if (r == 0) {
            break;
        }
        resp->len += (size_t)r;
    }

    /* 半包当失败处理：把残缺 JSON 交给解析器只会得到"命令非法"这种假结论 */
    if (!esp_http_client_is_complete_data_received(cli)) {
        APP_LOGW(TAG, "resp_incomplete", "len=%u", (unsigned)resp->len);
        out = APP_ERR_HTTP;
        goto done;
    }

    resp->buf = buf;
    buf = NULL;
    resp->status = esp_http_client_get_status_code(cli);
    out = APP_OK;

done:
    if (buf != NULL) {
        heap_caps_free(buf);
    }
    /* 失败或服务端要求关闭：close() 只断传输层、把状态机打回 INIT，handle 留给
     * 本任务下次复用。成功且 keep-alive 时刻意不 close —— 这正是省 TLS 握手的地方。 */
    if (out != APP_OK || server_close) {
        (void)esp_http_client_close(cli);
    }
    if (ephemeral) {
        (void)esp_http_client_cleanup(cli);
    }
    return out;
}

app_err_t http_request(const app_http_req_t *req, app_http_resp_t *resp)
{
    /* 失败路径（离线 / 参数错 / 连接失败）不会写 resp，而调用方**无条件** http_resp_free()。
     * 不在这里清零，resp->buf 就是栈上垃圾，free 下去直接 assert（真机首启实测崩溃）。 */
    if (resp != NULL) {
        memset(resp, 0, sizeof(*resp));
        resp->status = -1;
    }
    return http_request_once(req, resp);
}

app_err_t net_request_retry(const app_http_req_t *req, app_http_resp_t *resp, uint8_t max_attempts)
{
    if (req == NULL || resp == NULL || max_attempts == 0) {
        return APP_ERR_INVALID_ARG;
    }

    net_backoff_t bo;
    net_backoff_init(&bo, 500, 30000, esp_random());
    bool auth_retried = false;

    for (uint8_t attempt = 1; attempt <= max_attempts; attempt++) {
        const app_err_t err = http_request_once(req, resp);
        if (err != APP_OK) {
            /* 传输层失败（含离线）：按退避重试，最后一轮直接返回 */
            if (attempt == max_attempts) {
                return err;
            }
            const uint32_t wait_ms = net_backoff_next_ms(&bo);
            APP_LOGW(TAG, "retry_transport", "attempt=%u wait=%u err=%d",
                     (unsigned)attempt, (unsigned)wait_ms, (int)err);
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
            continue;
        }

        switch (net_classify_status(resp->status)) {
        case NET_ACT_OK:
            net_backoff_on_success(&bo);
            return APP_OK;

        case NET_ACT_AUTH:
            if (auth_retried || attempt == max_attempts) {
                return APP_ERR_AUTH;
            }
            auth_retried = true;
            net_invalidate_token();
            APP_LOGW(TAG, "auth_retry", "status=%d", resp->status);
            http_resp_free(resp);
            continue; /* 立刻重来一次换令牌后的请求，不退避 */

        case NET_ACT_RETRY: {
            if (attempt == max_attempts) {
                return APP_ERR_HTTP;
            }
            const uint32_t wait_ms = net_backoff_next_ms(&bo);
            APP_LOGW(TAG, "retry_status", "status=%d attempt=%u wait=%u",
                     resp->status, (unsigned)attempt, (unsigned)wait_ms);
            http_resp_free(resp);
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
            continue;
        }

        case NET_ACT_FAIL:
        default:
            return APP_ERR_HTTP;
        }
    }

    return APP_ERR_HTTP;
}

app_err_t net_ticket_get(const char *asset_id, const char *layer,
                         char *out_url, size_t cap, uint32_t *ttl_s)
{
    if (asset_id == NULL || layer == NULL || out_url == NULL || cap == 0) {
        return APP_ERR_INVALID_ARG;
    }

    char url[URL_MAX];
    snprintf(url, sizeof(url), "%s/v1/assets/%s/download-url?layer=%s", s_base_url, asset_id, layer);

    app_http_req_t rq = { .method = "GET", .url = url, .auth_scheme = "Device" };
    app_http_resp_t rs = {0};

    const app_err_t err = net_request_retry(&rq, &rs, 3);
    if (err != APP_OK) {
        const int status = rs.status;
        http_resp_free(&rs);
        /* 404 要单独区分出来：照片已被删除，拿到「可重试」的 HTTP 错误码会让上层
         * 永远重试一条不可能成功的命令，堵住整条队列（先清掉队头才有后面的事） */
        if (status == 404) {
            return APP_ERR_NOT_FOUND;
        }
        return err;
    }

    uint64_t ttl = 0;
    const app_err_t parse = app_json_get_str((const char *)rs.buf, rs.len, "url", out_url, cap, NULL);
    const app_err_t parse_ttl = app_json_get_u64((const char *)rs.buf, rs.len, "expires_in", &ttl);
    http_resp_free(&rs);

    if (parse != APP_OK) {
        return (parse == APP_ERR_NO_MEM) ? APP_ERR_NO_MEM : APP_ERR_PARSE;
    }
    if (parse_ttl == APP_OK && ttl_s != NULL) {
        *ttl_s = (ttl > APP_NET_TICKET_TTL_MAX_S) ? APP_NET_TICKET_TTL_MAX_S : (uint32_t)ttl;
    }
    return APP_OK;
}

/* --------------------------------------------------------------- search */

/** 最小 JSON 字符串转义：只处理会破坏 JSON 的两个字符，控制字符直接丢 */
static size_t json_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p != '\0'; p++) {
        if (*p < 0x20) {
            continue; /* ASR / 控制台都不该带控制字符；丢掉比转义成 \u00XX 更省事 */
        }
        if (*p == '"' || *p == '\\') {
            if (o + 2U >= cap) {
                break;
            }
            out[o++] = '\\';
            out[o++] = (char)*p;
            continue;
        }
        if (o + 1U >= cap) {
            break;
        }
        out[o++] = (char)*p;
    }
    out[o] = '\0';
    return o;
}

app_err_t net_search(const char *text, uint8_t top_k, const char *modality,
                     app_search_result_t *out)
{
    if (text == NULL || text[0] == '\0' || out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    if (top_k == 0U) {
        top_k = 1U;
    }
    if (top_k > APP_SEARCH_MAX) {
        top_k = APP_SEARCH_MAX;
    }

    char esc[264];
    (void)json_escape(text, esc, sizeof(esc));

    char body[352];
    const char *mod = (modality != NULL && modality[0] != '\0') ? modality : "text";
    const int n = snprintf(body, sizeof(body),
                           "{\"text\":\"%s\",\"top_k\":%u,\"input_modality\":\"%s\"}",
                           esc, (unsigned)top_k, mod);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        return APP_ERR_INVALID_ARG;
    }

    char url[URL_MAX];
    snprintf(url, sizeof(url), "%s/v1/devices/dialog/query", s_base_url);

    /* 检索是只读的：不带 Idempotency-Key（那是写接口的语义），失败重试一次即可 —
     * 桩引擎按 created_at 稳定排序，重试不会给出不同列表 */
    app_http_req_t rq = {
        .method = "POST",
        .url = url,
        .auth_scheme = "Device",
        .content_type = "application/json",
        .body = (const uint8_t *)body,
        .body_len = (size_t)n,
    };

    app_http_resp_t rs = {0};
    const app_err_t err = net_request_retry(&rq, &rs, 2);
    if (err != APP_OK) {
        const int status = rs.status;
        http_resp_free(&rs);
        if (status == 401 || status == 403) {
            return APP_ERR_AUTH;
        }
        return err;
    }

    char status[16];
    const app_err_t st_err =
        app_json_get_str((const char *)rs.buf, rs.len, "result.status", status, sizeof(status), NULL);
    if (st_err != APP_OK) {
        http_resp_free(&rs);
        return APP_ERR_PARSE;
    }
    /* `degraded` 必须与 matched 同路解析：引擎降级但**仍有候选**，PRD §5 L4 的裁定是
     * 「正常出图 + 角标」。旧实现把 degraded 当 NOT_FOUND 整份丢掉候选，
     * 屏上于是变成一张空页面 —— 用「结果可能不准」的旗号什么结果都不给。
     * 只有真正的 not_found 才没有可用列表。 */
    const bool matched  = strcmp(status, "matched") == 0;
    const bool degraded = strcmp(status, "degraded") == 0;
    if (!matched && !degraded) {
        http_resp_free(&rs);
        return APP_ERR_NOT_FOUND;
    }

    size_t items = 0;
    if (app_json_array_len((const char *)rs.buf, rs.len, "result.items", &items) != APP_OK) {
        http_resp_free(&rs);
        return APP_ERR_PARSE;
    }
    if (items == 0U) {
        /* 降级但零候选：屏上只能出「没有找到」 */
        http_resp_free(&rs);
        return APP_ERR_NOT_FOUND;
    }
    if (items > APP_SEARCH_MAX) {
        items = APP_SEARCH_MAX; /* 产品上限 9；多出来的不是错误，只是本机一页放不下 */
    }

    uint8_t payload[APP_SEARCH_FLAGS_OFF(APP_SEARCH_MAX) + 1U];
    payload[0] = (uint8_t)items;

    for (size_t i = 0; i < items; i++) {
        char path[48];
        snprintf(path, sizeof(path), "result.items[%u].asset_id", (unsigned)i);

        char id[APP_SEARCH_ID_MAX];
        if (app_json_get_str((const char *)rs.buf, rs.len, path, id, sizeof(id), NULL) != APP_OK) {
            http_resp_free(&rs);
            return APP_ERR_PARSE;
        }
        /* 定长 36 是本项目 uuid 的唯一形态；长度不对说明契约变了，别硬塞进定长槽 */
        if (strlen(id) != APP_SEARCH_ID_LEN) {
            http_resp_free(&rs);
            return APP_ERR_PARSE;
        }
        memcpy(payload + 1U + i * APP_SEARCH_ID_LEN, id, APP_SEARCH_ID_LEN);
    }

    payload[APP_SEARCH_FLAGS_OFF(items)] = degraded ? (uint8_t)APP_SEARCH_FLAG_DEGRADED : (uint8_t)0U;

    http_resp_free(&rs);
    return app_search_parse(payload, APP_SEARCH_FLAGS_OFF(items) + 1U, out);
}

/* --------------------------------------------------------- 语音上行（传输层） */

app_err_t net_voice_query(const uint8_t *wav, size_t wav_len, uint32_t audio_ms,
                          const char *idem_key, uint32_t timeout_ms,
                          app_http_resp_t *resp)
{
    if (resp == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    /* 失败路径不会写 resp，而调用方**无条件** http_resp_free() —— 先清零 */
    memset(resp, 0, sizeof(*resp));
    resp->status = -1;

    if (wav == NULL || wav_len < 44U || wav_len > APP_NET_VOICE_WAV_MAX) {
        APP_LOGE(TAG, "voice_wav_bad", "len=%u max=%u", (unsigned)wav_len,
                 (unsigned)APP_NET_VOICE_WAV_MAX);
        return APP_ERR_INVALID_ARG;
    }
    if (idem_key == NULL || idem_key[0] == '\0') {
        return APP_ERR_INVALID_ARG;
    }
    if (!s_online) {
        return APP_ERR_OFFLINE;
    }

    char url[URL_MAX];
    const int un = snprintf(url, sizeof(url), "%s/v1/devices/voice/query", s_base_url);
    if (un <= 0 || (size_t)un >= sizeof(url)) {
        return APP_ERR_INVALID_ARG;
    }

    char audio_hdr[12];
    const int an = snprintf(audio_hdr, sizeof(audio_hdr), "%u", (unsigned)audio_ms);
    if (an <= 0 || (size_t)an >= sizeof(audio_hdr)) {
        return APP_ERR_INVALID_ARG;
    }

    const uint32_t per_try = (timeout_ms != 0U) ? timeout_ms : APP_NET_VOICE_SOCKET_MS;
    const uint64_t t0_us   = (uint64_t)esp_timer_get_time();

    for (uint8_t attempt = 1U; attempt <= 2U; attempt++) {
        const uint32_t used = (uint32_t)(((uint64_t)esp_timer_get_time() - t0_us) / 1000ULL);
        if (used >= APP_NET_VOICE_DEADLINE_MS) {
            return APP_ERR_TIMEOUT; /* 预算耗尽：连一次连接握手都放不下了 */
        }
        const uint32_t left = APP_NET_VOICE_DEADLINE_MS - used;
        /* 每次尝试的超时必须**收紧到剩余预算**，否则第二次尝试会让总时长破 6.5s */
        const uint32_t sock = (per_try < left) ? per_try : left;

        app_http_req_t rq = {
            .method       = "POST",
            .url          = url,
            .auth_scheme  = "Device",
            .idem_key     = idem_key,
            .content_type = "audio/wav",
            .header_name  = "X-Audio-Ms",
            .header_value = audio_hdr,
            .body         = wav,
            .body_len     = wav_len,
            .timeout_ms   = sock,
        };

        const app_err_t err = http_request(&rq, resp);
        if (err == APP_OK) {
            /* 拿到 HTTP 响应就算传输成功：4xx/5xx 是**业务结论**，
             * 由调用方按 resp->status 走 voice_query_classify_status() */
            APP_LOGI(TAG, "voice_query_sent", "bytes=%u attempt=%u status=%d used=%ums",
                     (unsigned)wav_len, (unsigned)attempt, resp->status,
                     (unsigned)(((uint64_t)esp_timer_get_time() - t0_us) / 1000ULL));
            return APP_OK;
        }

        const uint32_t used2 = (uint32_t)(((uint64_t)esp_timer_get_time() - t0_us) / 1000ULL);
        APP_LOGW(TAG, "voice_query_fail", "attempt=%u err=%d used=%ums", (unsigned)attempt,
                 (int)err, (unsigned)used2);

        if (attempt == 2U) {
            return err;
        }
        /* 第一次就把 socket 超时用满 = 服务端静默或链路极慢。再试一次必然破 6.5s，
         * 而用户正站在屏前等 —— 这里放弃比"再等 2.5s 然后同样失败"好 */
        if (used2 >= per_try) {
            return err;
        }
        /* 剩余预算不够一次 TCP/TLS 握手（实测 200~400ms）就别开新连接 */
        if ((APP_NET_VOICE_DEADLINE_MS - used2) < 400U) {
            return err;
        }
        /* 不退避，立刻重来：见头文件里「为什么不走 net_request_retry」 */
    }

    return APP_ERR_HTTP;
}

static void sntp_stop(void)
{
    if (!s_sntp_started) {
        return;
    }
    (void)esp_netif_sntp_deinit();
    s_sntp_started = false;
}

app_err_t net_time_sync(void)
{
    if (!s_online) {
        sntp_stop();
        return APP_ERR_OFFLINE;
    }
    if (net_time_valid()) {
        sntp_stop(); /* 时间已可信：不再让 SNTP 后台空转 */
        return APP_OK;
    }

    if (!s_sntp_started) {
        esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
        const esp_err_t ierr = esp_netif_sntp_init(&cfg);
        if (ierr != ESP_OK && ierr != ESP_ERR_INVALID_STATE) {
            APP_LOGW(TAG, "sntp_init_fail", "err=%d", (int)ierr);
            return APP_ERR_HTTP;
        }
        s_sntp_started = true;
    }

    /* init 只做一次，sync_wait 按需等；失败时保留 SNTP 后台重试，下一次成功即停。 */
    const esp_err_t err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(8000));
    if (err != ESP_OK) {
        APP_LOGW(TAG, "sntp_sync_fail", "err=%d", (int)err);
        return APP_ERR_TIMEOUT;
    }

    APP_LOGI(TAG, "time_synced", "epoch=%lld", (long long)time(NULL));
    sntp_stop();
    return APP_OK;
}
