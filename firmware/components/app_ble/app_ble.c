/**
 * app_ble.c — BLE 从机：配网凭据 + 配对码 + 状态回执
 *
 * 设计取向：**BLE 只是"另一块键盘和另一张配网表单"**。
 *
 *   写 9f7d0022（CRED）  → net_apply_wifi()  —— 与 AP 配网共用同一条切网路径
 *   写 9f7d0024（PAIR）  → EV_PAIR_CODE     —— 与触屏键盘共用一个状态机
 *   读 9f7d0021（INFO）  → sn / fw / 是否已绑（手机靠它认出"这是哪台相框"）
 *   读+通知 9f7d0023     → [stage, code]（手机靠它知道"配到哪一步了"）
 *
 * 这么做的理由很实际：配对与配网各自都已经有一套被真机验证过的状态机
 * （pair_flow 的失败计数/锁定/重放、prov_apply_and_switch 的 AP→STA 切换），
 * 蓝牙如果另起一套，就会出现「蓝牙配的网连不上」「蓝牙配的码不认」这类
 * 只在某条通道上复现的问题。
 *
 * 线程边界：
 *   - 本文件的回调跑在 NimBLE host 任务里，**禁止阻塞**：不发 HTTP、不写 NVS
 *     （net_apply_wifi 只搬内存 + 置标志 + notify，真正的切换在 net 任务）；
 *   - 读回调里做 snprintf 是允许的（微秒级），但不要在这里做 JSON 解析大循环。
 */
#include "app_ble.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"

#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "app_core.h"
#include "app_net.h"
#include "provision.h" /* prov_ap_ssid：广播名与 AP 热点名同源，用户看到的是同一个后缀 */

static const char *TAG = "app_ble";

/* UUID 一律按小端字节序书写：human 9f7d0020-...-0001 → 01 00 2c 3a 6f 8b ... */
static const ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x2c, 0x3a, 0x6f, 0x8b, 0x8d, 0x9f,
    0x6b, 0x4f, 0x5a, 0x3d, 0x20, 0x00, 0x7d, 0x9f);
static const ble_uuid128_t s_info_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x2c, 0x3a, 0x6f, 0x8b, 0x8d, 0x9f,
    0x6b, 0x4f, 0x5a, 0x3d, 0x21, 0x00, 0x7d, 0x9f);
static const ble_uuid128_t s_cred_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x2c, 0x3a, 0x6f, 0x8b, 0x8d, 0x9f,
    0x6b, 0x4f, 0x5a, 0x3d, 0x22, 0x00, 0x7d, 0x9f);
static const ble_uuid128_t s_status_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x2c, 0x3a, 0x6f, 0x8b, 0x8d, 0x9f,
    0x6b, 0x4f, 0x5a, 0x3d, 0x23, 0x00, 0x7d, 0x9f);
static const ble_uuid128_t s_pair_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x2c, 0x3a, 0x6f, 0x8b, 0x8d, 0x9f,
    0x6b, 0x4f, 0x5a, 0x3d, 0x24, 0x00, 0x7d, 0x9f);

/** 特征标识。用 arg 传指针而不是靠 UUID 比对：回调里少一次 128 位比较 */
enum { CH_INFO = 1, CH_CRED, CH_STATUS, CH_PAIR };
static const int k_ch_info   = CH_INFO;
static const int k_ch_cred   = CH_CRED;
static const int k_ch_status = CH_STATUS;
static const int k_ch_pair   = CH_PAIR;

/* 凭据分片缓冲：SSID(32) + '\0' + PSK(63) + 长度字节 */
#define CRED_CAP (PROV_SSID_MAX + 1 + PROV_PSK_MAX + 1)

static char     s_name[24];
static uint16_t s_h_info;
static uint16_t s_h_cred;
static uint16_t s_h_status;
static uint16_t s_h_pair;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;

static uint8_t  s_cred[CRED_CAP];
static uint16_t s_cred_need; /* 首片声明的总长（不含长度字节本身） */
static uint16_t s_cred_have;

static uint8_t  s_status[2]; /* [stage, code] */

/* ------------------------------------------------------------------ 状态回执 */

static void status_notify(void)
{
    if (s_conn == BLE_HS_CONN_HANDLE_NONE || s_h_status == 0) {
        return;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(s_status, sizeof(s_status));
    if (om == NULL) {
        return;
    }
    /* 通知失败不是错误：手机可能刚走开。读取端随时能读到同一个值 */
    (void)ble_gatts_notify_custom(s_conn, s_h_status, om);
}

static void status_set(uint8_t stage, uint8_t code)
{
    if (s_status[0] == stage && s_status[1] == code) {
        return;
    }
    s_status[0] = stage;
    s_status[1] = code;
    APP_LOGI(TAG, "status", "stage=%u code=%u", (unsigned)stage, (unsigned)code);
    status_notify();
}

/* ------------------------------------------------------------------ 写凭据 */

/**
 * 凭据分片拼接。格式与蝴蝶/Nest 逐字节相同：`[总长 u8]SSID\0PASSWORD`。
 *
 * 为什么自己拼而不是让每片独立解析：微信一次 write 只有 20 字节，
 * 中文 SSID（UTF-8 3 字节/字）很容易超过一片。分片必须在设备侧拼回完整串再校验，
 * 否则「半边密码」会被当成合法短密码写进 NVS。
 */
static void cred_append(const uint8_t *p, uint16_t n)
{
    if (n == 0) {
        return;
    }
    if (s_cred_need == 0) {
        /* 首片：第 0 字节是总长 */
        const uint8_t need = p[0];
        if (need == 0 || need >= CRED_CAP) {
            APP_LOGW(TAG, "cred_bad_len", "need=%u", (unsigned)need);
            status_set(APP_BLE_STAGE_IDLE, APP_BLE_CODE_BAD_CRED);
            return;
        }
        s_cred_need = need;
        s_cred_have = 0;
        p++;
        n--;
    }

    const uint16_t room = (uint16_t)(s_cred_need - s_cred_have);
    if (n > room) {
        n = room; /* 多出来的字节丢弃：上游拼接错误，不该写进缓冲尾部 */
    }
    memcpy(s_cred + s_cred_have, p, n);
    s_cred_have = (uint16_t)(s_cred_have + n);

    if (s_cred_have < s_cred_need) {
        return; /* 还没收完，等下一片 */
    }

    /* 收齐：拆 SSID / PSK。分隔符必须存在 —— 没有 NUL 说明上游拼错了 */
    uint16_t sep = 0;
    while (sep < s_cred_have && s_cred[sep] != 0) {
        sep++;
    }
    if (sep >= s_cred_have) {
        APP_LOGW(TAG, "cred_no_sep", "len=%u", (unsigned)s_cred_have);
        status_set(APP_BLE_STAGE_IDLE, APP_BLE_CODE_BAD_CRED);
        s_cred_need = 0;
        s_cred_have = 0;
        return;
    }

    s_cred[s_cred_have] = '\0'; /* 保证 PSK 以 NUL 结尾（缓冲留了余量） */
    const char *ssid = (const char *)s_cred;
    const char *psk  = (const char *)s_cred + sep + 1;

    const app_err_t err = net_apply_wifi(ssid, psk);
    APP_LOGI(TAG, "cred", "ssid_len=%u psk_len=%u err=%d",
             (unsigned)sep, (unsigned)strlen(psk), (int)err);

    s_cred_need = 0;
    s_cred_have = 0;
    memset(s_cred, 0, sizeof(s_cred));

    status_set(err == APP_OK ? APP_BLE_STAGE_CRED_OK : APP_BLE_STAGE_IDLE,
               err == APP_OK ? APP_BLE_CODE_OK : APP_BLE_CODE_BAD_CRED);
}

/**
 * 配对码：6 个 ASCII 数字，一次写全。
 *
 * 不做"逐位注入 EV_PAIR_KEY"：那条通道是单槽的（只存最后一次按键），
 * 连发 6 个事件必丢位，用户会看到手机上全绿、相框上只亮 2 个格子。
 * 整串交给 pair_flow_set_code，与触屏输满得到的状态完全一致。
 */
static void pair_write(const uint8_t *p, uint16_t n)
{
    if (n != PAIR_CODE_LEN) {
        APP_LOGW(TAG, "pair_bad_len", "len=%u", (unsigned)n);
        status_set(APP_BLE_STAGE_NET_UP, APP_BLE_CODE_CLAIM_FAILED);
        return;
    }
    app_event_t ev = {0};
    ev.id  = EV_PAIR_CODE;
    ev.len = (uint16_t)(n + 1);
    for (uint16_t i = 0; i < n; i++) {
        ev.p.raw[i] = p[i];
    }
    ev.p.raw[n] = 0;
    status_set(APP_BLE_STAGE_NET_UP, APP_BLE_CODE_PENDING);
    if (app_event_post(&ev) != APP_OK) {
        APP_LOGW(TAG, "pair_dropped", "");
        status_set(APP_BLE_STAGE_NET_UP, APP_BLE_CODE_CLAIM_FAILED);
    }
}

/* ------------------------------------------------------------------ GATT */

/**
 * 构造 INFO JSON 并通过 NOTIFY 主动推一份。
 *
 * 真机（iOS 微信）坑：纯只读特征的 readBLECharacteristicValue 结果不上报，
 * onBLECharacteristicValueChange 只收到空帧（INFO len=0）。所以不能等手机来读：
 * 手机一订阅 CCCD 就推、read 回调里也推，两条路都覆盖。buf 不带 device_id，
 * sn 是"这台是谁"的全部信息；关键布尔量前置，单次 ATT 帧只有 20~61B。
 */
static void info_notify(void)
{
    if (s_conn == BLE_HS_CONN_HANDLE_NONE || s_h_info == 0) {
        return;
    }
    net_status_t st;
    const bool has_wifi = (net_status(&st) == APP_OK) && st.has_wifi;
    char buf[192];
    const int n = snprintf(buf, sizeof(buf),
                           "{\"paired\":%d,\"wifi\":%d,\"sn\":\"%s\"}",
                           net_is_paired() ? 1 : 0, has_wifi ? 1 : 0, net_sn());
    if (n <= 0) {
        return;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, (uint16_t)n);
    if (om == NULL) {
        return;
    }
    (void)ble_gatts_notify_custom(s_conn, s_h_info, om);
    APP_LOGI(TAG, "info_notify", "len=%d", n);
}

static int chr_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    const int which = (int)(intptr_t)arg;

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if (which == CH_INFO) {
            /* wifi 决定小程序出不出「选 Wi-Fi / 输密码」屏；sn 是设备身份。
             * 两者都必须在单次 ATT 帧内（20~61B），故布尔量前置、不塞 fw/model。
             * read 结果同时经 GATT 响应与 NOTIFY 两路给出，覆盖 iOS 微信丢 read 的问题。 */
            net_status_t st;
            const bool   has_wifi = (net_status(&st) == APP_OK) && st.has_wifi;
            char buf[192];
            const int n = snprintf(buf, sizeof(buf),
                                   "{\"paired\":%d,\"wifi\":%d,\"sn\":\"%s\"}",
                                   net_is_paired() ? 1 : 0, has_wifi ? 1 : 0,
                                   net_sn());
            if (n <= 0) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            APP_LOGI(TAG, "info_read", "len=%d paired=%d wifi=%d",
                     n, net_is_paired() ? 1 : 0, has_wifi ? 1 : 0);
            if (os_mbuf_append(ctxt->om, buf, (uint16_t)n) != 0) {
                return BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            info_notify();
            return 0;
        }
        if (which == CH_STATUS) {
            return (os_mbuf_append(ctxt->om, s_status, sizeof(s_status)) == 0)
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case BLE_GATT_ACCESS_OP_WRITE_CHR: {
        uint8_t tmp[64];
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len > sizeof(tmp)) {
            len = sizeof(tmp);
        }
        if (ble_hs_mbuf_to_flat(ctxt->om, tmp, sizeof(tmp), &len) != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        if (which == CH_CRED) {
            /* 诊断：真机 iOS 微信写凭据 10008 时字节根本不出手机，串口必须能区分
             * 「手机没发」和「固件收到但拼错」——前者这里一条都没有。 */
            APP_LOGI(TAG, "cred_write", "len=%u", (unsigned)len);
            cred_append(tmp, len);
        } else if (which == CH_PAIR) {
            APP_LOGI(TAG, "pair_write", "len=%u", (unsigned)len);
            pair_write(tmp, len);
        } else {
            return BLE_ATT_ERR_UNLIKELY;
        }
        return 0;
    }

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &s_info_uuid.u,
                .access_cb = chr_access,
                .arg = (void *)&k_ch_info,
                /* READ 之外必须带 NOTIFY：iOS 微信对只读特征的 read 结果可能不上报 */
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_info,
            },
            {
                /* 带响应与不带响应都要开：微信 writeBLECharacteristicValue
                 * 走的是带响应写，而部分安卓机在长包时会降级成 no-rsp */
                .uuid = &s_cred_uuid.u,
                .access_cb = chr_access,
                .arg = (void *)&k_ch_cred,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_h_cred,
            },
            {
                .uuid = &s_status_uuid.u,
                .access_cb = chr_access,
                .arg = (void *)&k_ch_status,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_status,
            },
            {
                .uuid = &s_pair_uuid.u,
                .access_cb = chr_access,
                .arg = (void *)&k_ch_pair,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_h_pair,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ------------------------------------------------------------------ 广播 */

static int gap_event(struct ble_gap_event *event, void *arg);

static void advertise(void)
{
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    /* 只放服务 UUID，不放名字：128 位 UUID 占 18 字节，31 字节的广播包
     * 再塞一个 UTF-8 中文名就溢出了。名字放扫描响应里 */
    fields.uuids128 = &s_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        APP_LOGW(TAG, "adv_fields", "rc=%d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp = {0};
    rsp.name = (const uint8_t *)s_name;
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        APP_LOGW(TAG, "adv_rsp", "rc=%d", rc);
    }

    struct ble_gap_adv_params params = {0};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        APP_LOGW(TAG, "adv_start", "rc=%d", rc);
    } else {
        APP_LOGI(TAG, "advertising", "name=%s", s_name);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn = event->connect.conn_handle;
            APP_LOGI(TAG, "connected", "handle=%u", (unsigned)s_conn);
            status_notify(); /* 一连上就先给一次当前状态，手机不必先读再等 */
        } else {
            APP_LOGW(TAG, "connect_fail", "status=%d", event->connect.status);
            advertise();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        APP_LOGI(TAG, "disconnected", "reason=%d", event->disconnect.reason);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        /* 断开后必须重新广播：不重开的话「配完一次就再也搜不到这台相框」，
         * 而换手机重配、家人代配都发生在第一次断开之后。 */
        advertise();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        return 0;

    case BLE_GAP_EVENT_MTU:
        APP_LOGI(TAG, "mtu", "value=%d", event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        /* 手机一打开 notify 就主动推一份 INFO，不等它再发 read。
         * iOS 微信的 read 结果可能不上报，订阅事件是唯一可靠时机。
         * 不区分 INFO/STATUS 的 CCCD：多推一份 INFO 无害，手机按特征 ID 过滤。 */
        if (event->subscribe.cur_notify && !event->subscribe.prev_notify) {
            APP_LOGI(TAG, "notify_subscribed", "attr=%u",
                     (unsigned)event->subscribe.attr_handle);
            info_notify();
        }
        return 0;

    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ 生命周期 */

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    uint8_t own_addr_type = 0;
    if (ble_hs_id_infer_auto(0, &own_addr_type) != 0) {
        APP_LOGE(TAG, "addr_fail", "");
        return;
    }
    advertise();
}

static void on_reset(int reason)
{
    APP_LOGW(TAG, "host_reset", "reason=%d", reason);
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();          /* 直到 nimble_port_stop() */
    nimble_port_freertos_deinit();
}

/* 事件订阅：屏幕上的状态变化顺带告诉手机一声。
 * 只订阅"用户能感知的阶段变化"，不订阅检索/照片（手机不关心）。 */
static void on_event(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL) {
        return;
    }
    switch (ev->id) {
    case EV_NET_UP:
        status_set(APP_BLE_STAGE_NET_UP, APP_BLE_CODE_OK);
        break;

    case EV_PAIR_BOUND:
        status_set(APP_BLE_STAGE_BOUND, APP_BLE_CODE_OK);
        break;

    case EV_PAIR_PROGRESS: {
        /* p.raw[2] 是 pair_result_t：0 还没结果 / 非 0 为上次结果。
         * 只把"失败"回传，成功的通路是 EV_PAIR_BOUND（它是"已经拿到凭据"的事实） */
        if (ev->len >= 3 && ev->p.raw[2] != 0) {
            status_set(APP_BLE_STAGE_NET_UP, APP_BLE_CODE_CLAIM_FAILED);
        }
        break;
    }

    default:
        break;
    }
}

app_err_t ble_init(void)
{
    /* 广播名与 AP 热点同名后缀：用户在两处看到的是同一台设备，不会怀疑搞错了 */
    char suffix[8];
    prov_ap_ssid(net_sn(), suffix, sizeof(suffix));
    snprintf(s_name, sizeof(s_name), "相册-%s", suffix);

    s_status[0] = net_is_paired() ? APP_BLE_STAGE_BOUND : APP_BLE_STAGE_IDLE;
    s_status[1] = APP_BLE_CODE_OK;

    const esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        APP_LOGE(TAG, "port_init_fail", "err=%d", (int)err);
        return APP_ERR_NO_MEM;
    }

    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_svcs);
    }
    if (rc != 0) {
        APP_LOGE(TAG, "gatt_fail", "rc=%d", rc);
        return APP_ERR_IO;
    }
    (void)ble_svc_gap_device_name_set(s_name);

    if (app_event_subscribe(EV_NET_UP, on_event, NULL) != APP_OK ||
        app_event_subscribe(EV_PAIR_BOUND, on_event, NULL) != APP_OK ||
        app_event_subscribe(EV_PAIR_PROGRESS, on_event, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "hint=status_notify_degraded");
    }

    nimble_port_freertos_init(host_task);
    APP_LOGI(TAG, "started", "name=%s svc=%s", s_name, APP_BLE_SVC_UUID);
    return APP_OK;
}

bool ble_connected(void)
{
    return s_conn != BLE_HS_CONN_HANDLE_NONE;
}
