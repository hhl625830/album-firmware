/**
 * wifi_ps_policy.h — Wi-Fi 省电模式判据（纯逻辑，host 可测）
 *
 * 背景：STA 连上后开 WIFI_PS_MIN_MODEM 可让射频在 DTIM 间睡觉，是相框待机
 * 省电的大头。但有两个场景绝不能开：
 *   1. 配网 APSTA：本机的 SoftAP 要持续发 beacon，手机才能发现并连上；
 *      STA 侧 modem sleep 会让 AP 侧 beacon 调度受扰，配网页打不开。
 *   2. 未连上（无 IP）：没有 DTIM 可跟，开了也没有省电收益。
 *
 * 所以判据收敛成一个纯函数：只有「STA 在线 且 不在配网」才允许 modem sleep。
 * 真正的 esp_wifi_set_ps() 调用留在 app_net.c；这里只做决定，host 穷举。
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 本次链路状态下应使用的 Wi-Fi PS 是否允许 modem sleep。
 * true  → 调用方设 WIFI_PS_MIN_MODEM
 * false → 调用方设 WIFI_PS_NONE
 *
 * online      : STA 已拿到 IP（IP_EVENT_STA_GOT_IP 后置位）
 * provisioning: 处于配网 APSTA 模式（net_provision_start 置位）
 */
bool wifi_ps_modem_sleep_allowed(bool online, bool provisioning);

#ifdef __cplusplus
}
#endif
