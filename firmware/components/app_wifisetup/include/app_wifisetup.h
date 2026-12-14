/**
 * app_wifisetup.h — 设备端 Wi-Fi 配网覆盖页状态机（V1.9 T35 骨架）
 *
 * 分层：只依赖 app_core（事件/快照/日志）与 app_net（扫描 API），
 * **不依赖 app_display / app_ui_model**。场景与文案由后续 T35 UI 半块经事件接入，
 * 本组件不发任何场景事件。
 *
 * 内存：扫描结果固定表 12 × 40B = 480B，一次从 PSRAM 取好，不随扫描次数增长；
 * 内部 RAM 只有状态枚举、SSID 缓冲与指针（<100B）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"
#include "app_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 12 条上限与 app_net 缓存一致：列表只放设备内存，不上云。 */
#define APP_WIFISETUP_MAX_AP NET_WIFI_SCAN_MAX

/**
 * 六步主路径 + §3.3 十条失败/中断分支收敛后的状态。
 *
 * 刻意把「扫不到」「驱动失败」「密码错」「超时」「中途退出」分成不同状态：
 * 合成一个 FAILED 就无法保证「密码错留在密码页」「超时不踢回扫描」
 * 这两条产品约束，而它们正是 A12/A13 的判据。
 */
typedef enum {
    APP_WIFISETUP_ST_IDLE = 0,      /* 未进入配网覆盖页 */
    APP_WIFISETUP_ST_SCANNING,      /* 第 2 步：正在搜索 Wi-Fi */
    APP_WIFISETUP_ST_LIST,          /* 第 3 步：列表可读可点 */
    APP_WIFISETUP_ST_PASSWORD,      /* 第 4 步：已选 SSID，等待输密码 */
    APP_WIFISETUP_ST_CONNECTING,    /* 第 5 步：已受理连接，等待 EV_NET_UP */
    APP_WIFISETUP_ST_CONNECTED,     /* 第 6 步：连接成功，由 EV_NET_UP 收敛 */

    /* ---- 失败 / 中断分支（§3.3） ---- */
    APP_WIFISETUP_ST_SCAN_EMPTY,    /* 扫不到任何网络：给「再扫一次/返回」 */
    APP_WIFISETUP_ST_SCAN_FAILED,   /* 驱动/取结果失败：给「再扫一次/返回」 */
    APP_WIFISETUP_ST_AUTH_FAILED,   /* 密码错/认证失败：留密码页、清密码（T37） */
    APP_WIFISETUP_ST_CONNECT_TIMEOUT, /* 超时/DHCP：给重试/返回列表（T37） */
    APP_WIFISETUP_ST_CANCELLED      /* 用户中途退出：PSK 已清、回 IDLE 前的可观测态 */
} app_wifisetup_state_t;

/** 初始化：只分配一次 480B PSRAM 固定表；重复调用幂等。 */
app_err_t app_wifisetup_init(void);

app_wifisetup_state_t app_wifisetup_state(void);

/** 是否处于配网覆盖页（IDLE / CANCELLED（瞬时）/ CONNECTED 之外）。 */
bool app_wifisetup_active(void);

/**
 * 入口：检查 paired 后发起异步扫描。
 *
 * paired=false → APP_ERR_AUTH，状态保持 IDLE（调用方应改发 EV_UI_PROV_HINT）；
 * 已有一轮在途 → APP_ERR_BUSY；驱动拒绝 → APP_ERR_WIFI + SCAN_FAILED。
 * 成功只表示**受理**，结果由 poll_scan() 收敛。
 */
app_err_t app_wifisetup_begin_scan(void);

/**
 * 轮询扫描收敛：SCANNING 时读 app_net 状态。
 * DONE 且 count>0 → LIST；count==0 → SCAN_EMPTY；FAILED → SCAN_FAILED。
 * 未在 SCANNING 调用返回 APP_ERR_INVALID_STATE。
 */
app_err_t app_wifisetup_poll_scan(void);

uint8_t app_wifisetup_scan_count(void);

/** 读第 index 条（0 起）；越界/未初始化返回 APP_ERR_INVALID_ARG。 */
app_err_t app_wifisetup_scan_item(uint8_t index, net_wifi_ap_t *out);

/** 列表选中第 index 条：记住 SSID，进入 PASSWORD（T36 接键盘后使用）。 */
app_err_t app_wifisetup_select(uint8_t index);

/** 任意状态退出：清目标 SSID（PSK 缓冲 T36 再加入并同样清空），回 IDLE。 */
app_err_t app_wifisetup_cancel(void);

/** 密码页按键：可打印字符、BKSP、SHIFT、ENTER、ESC。 */
app_err_t app_wifisetup_key(uint8_t key);

/** 连接失败结果：1=认证失败，2=超时；成功由 EV_NET_UP 收敛。 */
void app_wifisetup_connect_result(uint8_t cls);

/** 当前选中的 SSID（未选中返回空串，永不返回 NULL）。 */
const char *app_wifisetup_target_ssid(void);

#ifdef __cplusplus
}
#endif
