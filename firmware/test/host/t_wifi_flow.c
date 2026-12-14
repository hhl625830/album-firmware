#include "t.h"

#include <stddef.h>

#include "app_event.h"
#include "wifi_kbd.h"

/* T37 / T39 验收补充（相对原先 7 条 reason + 7 条 printable）：
 *   ① reason 值表驱动：15/204/2/4→auth(1)、201/205/其它→timeout(2)；
 *   ② 事件载荷 schema：条目 40B、整包 481B、字段字节账正好等于 sizeof，
 *      因此不可能藏一个 bssid[6]/MAC 字段；
 *   ③ 20s 本地超时在 app_wifisetup.c 的 poll_timer_cb() 内，依赖
 *      esp_timer_* / heap_caps_* / app_event_post / app_net_*，host harness
 *      未链接这些 ESP 组件。在不改产品代码、不堆一整套 ESP stub 的前提下
 *      无法 host 化，列入真机验收（详见交付报告）。
 *
 * 注：wifi_reason_to_result() 实现在 wifi_kbd.c（app_core 纯逻辑），run.sh 已链接。 */
int main(void)
{
    typedef struct {
        uint32_t    reason;
        uint8_t     want;
        const char *name;
    } reason_case_t;

    /* 值表驱动：多取几个「其它」边界，确保 default 分支不是只对 0 生效。 */
    static const reason_case_t kReasons[] = {
        { 15U,         1U, "reason 15 auth" },
        { 204U,        1U, "reason 204 auth" },
        { 2U,          1U, "reason 2 auth" },
        { 4U,          1U, "reason 4 auth" },
        { 201U,        2U, "reason 201 timeout" },
        { 205U,        2U, "reason 205 timeout" },
        { 0U,          2U, "unknown reason 0 timeout" },
        { 1U,          2U, "unknown reason 1 timeout" },
        { 3U,          2U, "unknown reason 3 timeout" },
        { 200U,        2U, "unknown reason 200 timeout" },
        { 999U,        2U, "unknown reason 999 timeout" },
        { 0xFFFFFFFFU, 2U, "unknown reason max timeout" },
    };

    t_begin("wifi_failure_mapping");
    for (size_t i = 0; i < sizeof(kReasons) / sizeof(kReasons[0]); i++) {
        t_eq_int(wifi_reason_to_result(kReasons[i].reason), kReasons[i].want,
                 kReasons[i].name);
    }

    t_begin("wifi_printable_keys");
    t_true(wifi_kbd_is_printable('a'), "lowercase printable");
    t_true(wifi_kbd_is_printable('Z'), "uppercase printable");
    t_true(wifi_kbd_is_printable('0'), "digit printable");
    t_true(wifi_kbd_is_printable('!'), "symbol printable");
    t_true(!wifi_kbd_is_printable(WIFI_KEY_BKSP), "backspace not printable");
    t_true(!wifi_kbd_is_printable(WIFI_KEY_ENTER), "enter not printable");
    t_true(!wifi_kbd_is_printable(WIFI_KEY_ESC), "escape not printable");

    /* 载荷 schema：编译期 _Static_assert 已在 app_event.h 钉住 40B；
     * 这里再用运行期断言把「40B / 481B / 字段布局 / 无隐藏字段」显式验收。 */
    t_begin("wifi_scan_event_schema");
    t_eq_int(sizeof(app_wifi_ap_t), 40, "ap entry fixed 40 bytes");
    t_eq_int(APP_WIFI_SCAN_MAX, 12, "scan max 12");
    t_eq_int(sizeof(app_wifi_scan_payload_t), 481, "payload 1+12*40 bytes");
    t_eq_int(offsetof(app_wifi_scan_payload_t, count), 0, "payload count at 0");
    t_eq_int(offsetof(app_wifi_scan_payload_t, ap), 1, "payload ap at 1");
    t_eq_int(offsetof(app_wifi_ap_t, ssid), 0, "ssid at offset 0");
    t_eq_int(offsetof(app_wifi_ap_t, rssi), 33, "rssi at offset 33");
    t_eq_int(offsetof(app_wifi_ap_t, auth), 34, "auth at offset 34");
    t_eq_int(offsetof(app_wifi_ap_t, reserved), 35, "reserved at offset 35");
    t_eq_int(sizeof(((app_wifi_ap_t *)0)->ssid), 33, "ssid 33 bytes");
    t_eq_int(sizeof(((app_wifi_ap_t *)0)->rssi), 1, "rssi 1 byte");
    t_eq_int(sizeof(((app_wifi_ap_t *)0)->auth), 1, "auth 1 byte");
    t_eq_int(sizeof(((app_wifi_ap_t *)0)->reserved), 5, "reserved 5 bytes");

    /* 字节账：33+1+1+5 == 40，无 padding、无额外字段 —— 字段表里放不下 bssid[6]/MAC。 */
    const size_t accounted =
        sizeof(((app_wifi_ap_t *)0)->ssid) +
        sizeof(((app_wifi_ap_t *)0)->rssi) +
        sizeof(((app_wifi_ap_t *)0)->auth) +
        sizeof(((app_wifi_ap_t *)0)->reserved);
    t_eq_int(accounted, sizeof(app_wifi_ap_t), "no hidden field (no bssid/MAC)");

    t_summary();
    return 0;
}
