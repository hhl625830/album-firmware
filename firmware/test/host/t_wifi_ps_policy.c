/**
 * t_wifi_ps_policy.c — Wi-Fi 省电判据的 host 穷举
 *
 * 这里错了不会立刻崩，而是「配网时手机扫不到热点」或「待机电流偏高」，
 * 都属于现场难复现的问题。四种状态组合全部穷举，外加典型迁移序列。
 */
#include "t.h"

#include "wifi_ps_policy.h"

static void test_truth_table(void)
{
    t_begin("wifi_ps_truth_table");

    /* 在线 + 非配网：唯一允许 modem sleep 的状态 */
    t_true(wifi_ps_modem_sleep_allowed(true, false), "online idle -> sleep allowed");

    /* 配网优先：哪怕 STA 恰好在线，APSTA 的 SoftAP 也要持续 beacon */
    t_true(!wifi_ps_modem_sleep_allowed(true, true), "online provisioning -> sleep denied");

    /* 未连上：没有 DTIM 可跟，开了也不省电 */
    t_true(!wifi_ps_modem_sleep_allowed(false, false), "offline -> sleep denied");
    t_true(!wifi_ps_modem_sleep_allowed(false, true), "offline provisioning -> sleep denied");
}

static void test_transitions(void)
{
    t_begin("wifi_ps_transitions");

    /* 开机未连 → 连上 → 进配网(APSTA) → 配网完成退回 STA → 断线 → 重连。
     * 每一步的判据都必须跟着走，尤其是「连上进配网」要从 allow 翻成 deny。 */
    t_true(!wifi_ps_modem_sleep_allowed(false, false), "boot offline");
    t_true(wifi_ps_modem_sleep_allowed(true, false), "got ip");
    t_true(!wifi_ps_modem_sleep_allowed(true, true), "enter provisioning");
    t_true(!wifi_ps_modem_sleep_allowed(false, true), "sta disconnected in provisioning");
    t_true(!wifi_ps_modem_sleep_allowed(false, false), "switch back to sta, not yet ip");
    t_true(wifi_ps_modem_sleep_allowed(true, false), "got ip again");
    t_true(!wifi_ps_modem_sleep_allowed(false, false), "link down");
}

int main(void)
{
    test_truth_table();
    test_transitions();
    t_summary();
    return 0;
}
