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
#include "esp_heap_caps.h"

static const char *TAG = "app_wifisetup";

/* 固定表：12×40B，一次分配。PSRAM 是硬要求 —— 内部 RAM 已 ~56%，
 * 这块不能挤占语音/photo 的连续栈。 */
static net_wifi_ap_t       *s_aps;
static uint8_t              s_ap_count;
static app_wifisetup_state_t s_state = APP_WIFISETUP_ST_IDLE;
static char                 s_target_ssid[33];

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
    s_ap_count = 0U;
    s_target_ssid[0] = '\0';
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
    /* 退出即清目标；T36 的 PSK 缓冲也必须在同一处 memset（本期还没有）。 */
    memset(s_target_ssid, 0, sizeof(s_target_ssid));
    s_ap_count = 0U;
    /* 退出立即回 IDLE（不二次确认）；CANCELLED 枚举留给 T37 在连接中退出时
     * 记录「PSK 已清」的一次性过渡，本骨架不制造不可观测的瞬时态。 */
    set_state(APP_WIFISETUP_ST_IDLE);
    APP_LOGI(TAG, "cancel", "state=idle");
    return APP_OK;
}

const char *app_wifisetup_target_ssid(void)
{
    return s_target_ssid;
}
