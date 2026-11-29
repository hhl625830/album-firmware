/**
 * wifi_ps_policy.c — Wi-Fi 省电模式判据（纯逻辑实现，见 wifi_ps_policy.h）
 *
 * 只用 libc，不含 esp 头。这条判据错了的后果是「配网时手机连不上热点」或
 * 「待机白耗电」，两者现场都不好复现，所以单独抽出来在 host 上穷举。
 */
#include "wifi_ps_policy.h"

bool wifi_ps_modem_sleep_allowed(bool online, bool provisioning)
{
    /* 配网优先：APSTA 下本机的 SoftAP 必须持续 beacon，不能被 STA 侧的
     * modem sleep 拖慢；未连上则没有 DTIM 可跟，开了也省不到电。 */
    return online && !provisioning;
}
