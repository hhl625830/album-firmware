/**
 * t_wifisetup.c — Wi-Fi 覆盖页状态机（app_wifisetup.c）的 host 验收
 *
 * 为什么值得把它搬上 host：这是 V1.9「点灰标 → 选网 → 输密码 → 连上」的
 * 唯一状态机，却因为依赖 esp_timer / heap_caps / app_event / app_ref / app_net
 * 一度没有任何 host 用例（验收记录 §七 已知边界 1）。后果不是「少测了几条」：
 * 真机主路径上的两个死锁（publish 后清空 AP 计数导致 select 必失败；认证失败 /
 * 超时后状态卡死导致重试必被拒）都是靠这一层的静态阅读才发现的 —— 屏上看似
 * 一切正常（ui_model 自己消费事件），设备却永远不会真的去连 Wi-Fi。
 *
 * 做法：给产品源码提供 esp_timer / esp_heap_caps / esp_log 的最小替身
 * （firmware/test/host/stubs/），其余（事件总线 / app_ref / app_state / app_net）
 * 在本文件内用假实现顶替，**不改一行产品代码**。时间由 advance_ms() 推进，
 * 100ms 的周期 timer 由假时钟手动触发 —— 20s 超时不再需要拿秒表等。
 *
 * 覆盖链路：
 *   - paired 闸门（未绑定绝不扫描、不发事件）
 *   - EV_UI_WIFI_OPEN → SCANNING → (100ms tick) → LIST → 事件投递
 *   - publish 之后 select / 键盘 / ENTER 仍可用（回归：AP 计数不得提前清零）
 *   - 20s 超时 → 回列表且可重选；认证失败 → 回密码页、清 PSK、SSID 保留
 *   - net_apply_wifi 失败 → 留在密码页并通知 UI（不出现「按了确定没反应」）
 *   - EV_NET_UP 收敛 → CONNECTED → 发 EV_WIFI_CLOSE
 *   - EV_WIFI_CLOSE → cancel：清 SSID/PSK、停 timer
 *   - PSK 上限 63、SHIFT 一次性大写、退格、ESC 退出
 *   - 空结果/驱动失败、ref 槽满下一拍重发、重扫入口（EV_UI_WIFI_OPEN）
 */
#include "t.h"

#include <stdint.h>
#include <string.h>

#include "app_event.h"
#include "app_net.h"
#include "app_ref.h"
#include "app_state.h"
#include "app_wifisetup.h"
#include "wifi_kbd.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"

/* ============================================================ 假平台 */

/* ---- 假 esp_timer：单实例周期 timer + 可控时钟 ---- */
struct esp_timer {
    esp_timer_cb_t cb;
    void          *arg;
    uint64_t       period_us;
    int            running;
};
static struct esp_timer g_timer;
static int64_t g_now_us;

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    g_timer.cb        = args->callback;
    g_timer.arg       = args->arg;
    g_timer.period_us = 0;
    g_timer.running   = 0;
    *out = &g_timer;
    return ESP_OK;
}

esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us)
{
    t->period_us = period_us;
    t->running   = 1;
    return ESP_OK;
}

esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    if (t != NULL) {
        t->running = 0;
    }
    return ESP_OK;
}

int64_t esp_timer_get_time(void)
{
    return g_now_us;
}

/* 推进假时钟：只在完整周期上触发回调；回调里 stop 后立刻停触发（与 IDF 行为一致：
 * stop 之后不会再回调，时间继续流逝）。 */
static void advance_ms(int ms)
{
    int remain_us = ms * 1000;
    while (g_timer.running && g_timer.period_us > 0 &&
           remain_us >= (int)g_timer.period_us) {
        g_now_us += (int64_t)g_timer.period_us;
        remain_us -= (int)g_timer.period_us;
        g_timer.cb(g_timer.arg);
    }
    g_now_us += remain_us;
}

/* ---- 假堆：忽略 caps ---- */
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps)
{
    (void)caps;
    return calloc(n, size);
}

/* ---- 假事件总线：队列 + 订阅表；dispatch 在测试线程里同步跑 ---- */
#define QMAX 32
#define SMAX 24

static app_event_t         g_q[QMAX];
static int                 g_qhead;
static int                 g_qcnt;
static app_event_id_t      g_sub_id[SMAX];
static app_event_handler_t g_sub_fn[SMAX];
static int                 g_subn;

static void q_reset(void)
{
    g_qhead = 0;
    g_qcnt  = 0;
}

static void q_push(const app_event_t *ev)
{
    if (g_qcnt >= QMAX) {
        return; /* 与真实总线「满即丢」同语义；测试里应永远不会满 */
    }
    g_q[(g_qhead + g_qcnt) % QMAX] = *ev;
    g_qcnt++;
}

static app_event_t *q_peek(void)
{
    return (g_qcnt > 0) ? &g_q[(g_qhead) % QMAX] : NULL;
}

app_err_t app_event_subscribe(app_event_id_t id, app_event_handler_t fn, void *ctx)
{
    (void)ctx;
    if (g_subn >= SMAX) {
        return APP_ERR_BUSY;
    }
    g_sub_id[g_subn] = id;
    g_sub_fn[g_subn] = fn;
    g_subn++;
    return APP_OK;
}

app_err_t app_event_post(const app_event_t *ev)
{
    q_push(ev);
    return APP_OK;
}

app_err_t app_event_post_ref(app_event_id_t id, app_ref_t *h)
{
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id    = id;
    ev.len   = (uint16_t)app_ref_len(h);
    ev.p.ptr = h;
    q_push(&ev);
    return APP_OK;
}

/* 分发队头一条（回调里新 post 的排到队尾，与真实总线 FIFO 一致） */
static void dispatch_one(void)
{
    if (g_qcnt == 0) {
        return;
    }
    const app_event_t ev = g_q[g_qhead];
    g_qhead = (g_qhead + 1) % QMAX;
    g_qcnt--;
    for (int i = 0; i < g_subn; i++) {
        if (g_sub_id[i] == ev.id) {
            g_sub_fn[i](&ev, NULL);
        }
    }
    if (ev.id == EV_WIFI_SCAN_RESULT && ev.p.ptr != NULL) {
        app_ref_release((app_ref_t *)ev.p.ptr);
    }
}

static void dispatch_all(void)
{
    for (int guard = 0; guard < QMAX * 2 && g_qcnt > 0; guard++) {
        dispatch_one();
    }
}

/* ---- 假 app_ref：单槽 ---- */
struct app_ref {
    uint8_t buf[600];
    size_t  len;
    int     used;
};
static struct app_ref g_ref;
static int            g_ref_busy;

app_err_t app_ref_alloc(size_t cap, app_ref_t **out)
{
    if (g_ref_busy || cap > sizeof(g_ref.buf)) {
        return APP_ERR_BUSY;
    }
    g_ref.len  = 0;
    g_ref.used = 1;
    *out = &g_ref;
    return APP_OK;
}

uint8_t *app_ref_data(app_ref_t *h)
{
    return h->buf;
}

size_t app_ref_len(const app_ref_t *h)
{
    return h->len;
}

app_err_t app_ref_commit(app_ref_t *h, size_t used)
{
    h->len = used;
    return APP_OK;
}

void app_ref_release(app_ref_t *h)
{
    if (h != NULL) {
        h->used = 0;
    }
}

/* ---- 假 app_state ---- */
static app_state_t g_state;

app_err_t app_state_get(app_state_t *out)
{
    *out = g_state;
    return APP_OK;
}

/* ---- 假 app_net：扫描缓存 + 连接受理记录 ---- */
static net_wifi_scan_state_t g_scan_state;
static net_wifi_ap_t         g_aps[NET_WIFI_SCAN_MAX];
static uint8_t               g_ap_n;
static int                   g_scan_starts;
static app_err_t             g_scan_err = APP_OK;
static int                   g_apply_calls;
static char                  g_apply_ssid[33];
static char                  g_apply_psk[65];
static app_err_t             g_apply_err = APP_OK;

app_err_t net_wifi_scan_start(void)
{
    if (g_scan_err != APP_OK) {
        return g_scan_err;
    }
    g_scan_starts++;
    g_scan_state = NET_WIFI_SCAN_RUNNING;
    return APP_OK;
}

net_wifi_scan_state_t net_wifi_scan_state(void)
{
    return g_scan_state;
}

uint8_t net_wifi_scan_copy(net_wifi_ap_t *out, uint8_t cap)
{
    uint8_t n = g_ap_n;
    if (n > cap) {
        n = cap;
    }
    if (out != NULL && n > 0U) {
        memcpy(out, g_aps, (size_t)n * sizeof(out[0]));
    }
    return n;
}

app_err_t net_apply_wifi(const char *ssid, const char *psk)
{
    g_apply_calls++;
    snprintf(g_apply_ssid, sizeof(g_apply_ssid), "%s", (ssid != NULL) ? ssid : "");
    snprintf(g_apply_psk, sizeof(g_apply_psk), "%s", (psk != NULL) ? psk : "");
    return g_apply_err;
}

/* ============================================================ 测试夹具 */

static void reset_all(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_now_us = 0;
    g_timer.running = 0;
    q_reset();
    g_subn = 0;
    memset(&g_ref, 0, sizeof(g_ref));
    g_ref_busy = 0;
    g_scan_state = NET_WIFI_SCAN_IDLE;
    g_ap_n = 0;
    memset(g_aps, 0, sizeof(g_aps));
    g_scan_starts = 0;
    g_scan_err = APP_OK;
    g_apply_calls = 0;
    g_apply_err = APP_OK;
    g_apply_ssid[0] = '\0';
    g_apply_psk[0] = '\0';
    (void)app_wifisetup_init();
}

static void post_simple(app_event_id_t id)
{
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    (void)app_event_post(&ev);
}

static void post_u8(app_event_id_t id, uint8_t b)
{
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    ev.len = 1;
    ev.p.raw[0] = b;
    (void)app_event_post(&ev);
}

/* 两条 AP：home(-40) / cafe(-70)，扫描已 DONE */
static void scan_ready(void)
{
    memset(g_aps, 0, sizeof(g_aps));
    snprintf(g_aps[0].ssid, sizeof(g_aps[0].ssid), "%s", "home");
    g_aps[0].rssi = -40;
    g_aps[0].auth = 3;
    snprintf(g_aps[1].ssid, sizeof(g_aps[1].ssid), "%s", "cafe");
    g_aps[1].rssi = -70;
    g_aps[1].auth = 0;
    g_ap_n = 2;
    g_scan_state = NET_WIFI_SCAN_DONE;
}

/* 走完「已绑定 → EV_UI_WIFI_OPEN → 扫描完成 → LIST」 */
static void to_list(void)
{
    g_state.paired = true;
    post_simple(EV_UI_WIFI_OPEN);
    dispatch_all();
    scan_ready();
    advance_ms(100);
    dispatch_all();
}

int main(void)
{
    /* ---------------------------------------------------------- A 入口闸门 */
    t_begin("wifisetup: paired 闸门与初始态");

    reset_all();
    t_eq_str(app_wifisetup_target_ssid(), "", "初始 target_ssid 为空串");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_IDLE, "初始 IDLE");
    t_true(!app_wifisetup_active(), "IDLE 不算 active");

    g_state.paired = false;
    t_eq_int(app_wifisetup_begin_scan(), APP_ERR_AUTH, "未绑定 begin_scan → AUTH");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_IDLE, "未绑定保持 IDLE");
    t_eq_int(g_scan_starts, 0, "未绑定 0 次扫描");

    post_simple(EV_UI_WIFI_OPEN);
    dispatch_all();
    t_eq_int(g_scan_starts, 0, "未绑定 EV_UI_WIFI_OPEN 不扫描");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_IDLE, "仍 IDLE");
    t_eq_int(g_qcnt, 0, "未绑定不发任何扫描事件");

    /* -------------------------------------------------- B 主路径（核心回归） */
    t_begin("wifisetup: 扫描 → 列表 → 选网（publish 后仍可选中）");

    reset_all();
    g_state.paired = true;
    post_simple(EV_UI_WIFI_OPEN);
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_SCANNING, "OPEN → SCANNING");
    t_eq_int(g_scan_starts, 1, "scan_start 被调 1 次");
    t_true(app_wifisetup_active(), "SCANNING 算 active");

    scan_ready();
    advance_ms(100);
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_LIST, "DONE → LIST");
    t_eq_int(g_qcnt, 1, "已投递 1 条 EV_WIFI_SCAN_RESULT");
    t_true(q_peek() != NULL && q_peek()->id == EV_WIFI_SCAN_RESULT, "事件 id 正确");
    t_eq_int((long)(q_peek() ? q_peek()->len : 0), (long)sizeof(app_wifi_scan_payload_t),
             "载荷长度 = 481");
    t_eq_int(app_wifisetup_scan_count(), 2, "LIST 状态 scan_count = 2");
    t_true(app_wifisetup_active(), "LIST 算 active");

    dispatch_all(); /* 模拟 ui_model 收下结果（本测试无订阅者，由 dispatch 统一 release ref） */
    t_eq_int(g_qcnt, 0, "分发后队列清空");

    /* ⚠️ 回归点：publish_result 曾把 s_ap_count 清零（"表已交给 ui_model"），
     * 于是 select() 的 index >= s_ap_count 恒真 —— 真机上点列表永远没反应，
     * 后面键盘/确定全被 INVALID_STATE 拒绝，设备永远不会去连 Wi-Fi。 */
    t_eq_int(app_wifisetup_select(0), APP_OK, "publish 之后 select(0) 仍成功");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_PASSWORD, "进入 PASSWORD");
    t_eq_str(app_wifisetup_target_ssid(), "home", "target_ssid=home");

    /* ------------------------------------------------------- C 越界与闸门 */
    t_begin("wifisetup: select 越界与状态闸门");

    reset_all();
    t_eq_int(app_wifisetup_select(0), APP_ERR_INVALID_STATE, "IDLE 下 select 拒绝");
    t_eq_int(app_wifisetup_key('a'), APP_ERR_INVALID_STATE, "IDLE 下 key 拒绝");

    to_list();
    t_eq_int(app_wifisetup_select(2), APP_ERR_INVALID_ARG, "越界 index=2 拒绝");
    t_eq_int(app_wifisetup_select(1), APP_OK, "index=1 成功");
    t_eq_str(app_wifisetup_target_ssid(), "cafe", "target_ssid=cafe");
    t_eq_int(app_wifisetup_select(0), APP_ERR_INVALID_STATE, "PASSWORD 下再 select 拒绝");

    /* ------------------------------------------- D 键盘 + SHIFT + 提交 */
    t_begin("wifisetup: 键盘 / SHIFT 一次性 / 退格 / ENTER 提交");

    t_eq_int(app_wifisetup_key('a'), APP_OK, "按 a");
    t_eq_int(app_wifisetup_key(WIFI_KEY_SHIFT), APP_OK, "按 SHIFT");
    t_eq_int(app_wifisetup_key('b'), APP_OK, "按 b（大写）");
    t_eq_int(app_wifisetup_key(WIFI_KEY_SHIFT), APP_OK, "再按 SHIFT");
    t_eq_int(app_wifisetup_key('c'), APP_OK, "按 c（小写）");
    t_eq_int(app_wifisetup_key(WIFI_KEY_BKSP), APP_OK, "退格");
    t_eq_int(app_wifisetup_key('5'), APP_OK, "按数字 5");
    t_eq_int(app_wifisetup_key(WIFI_KEY_BKSP), APP_OK, "再退格");
    t_eq_int(g_apply_calls, 0, "ENTER 前不调用 net_apply_wifi");
    t_eq_int(app_wifisetup_key(WIFI_KEY_ENTER), APP_OK, "ENTER 提交");
    t_eq_int(g_apply_calls, 1, "net_apply_wifi 被调 1 次");
    t_eq_str(g_apply_ssid, "cafe", "提交的 SSID");
    t_eq_str(g_apply_psk, "aB", "提交的 PSK：shift 一次性大写 + 退格");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_CONNECTING, "进入 CONNECTING");

    /* ------------------------------------------- E 20s 超时 → 回列表可重选 */
    t_begin("wifisetup: 20s 超时回列表，且重选可用");

    advance_ms(19900);
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_CONNECTING, "19.9s 仍在 CONNECTING");
    advance_ms(100);
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_LIST, "满 20s 超时 → 回 LIST");
    t_true(q_peek() != NULL && q_peek()->id == EV_WIFI_CONNECT_RESULT, "超时发 CONNECT_RESULT");
    t_eq_int((long)(q_peek() ? q_peek()->p.raw[0] : 0), 2, "超时 class=2");
    t_true(!g_timer.running, "超时后轮询 timer 已停");
    dispatch_all(); /* 同一事件喂回 wifisetup：状态已不在 CONNECTING/PASSWORD，应幂等忽略 */
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_LIST, "重复 CONNECT_RESULT 不破坏状态");
    t_eq_int(app_wifisetup_select(0), APP_OK, "超时后可重选同一 SSID");
    t_eq_str(app_wifisetup_target_ssid(), "home", "target_ssid=home");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_PASSWORD, "重选进 PASSWORD");

    /* ----------------------------------- F 认证失败 → 回密码页 / 清 PSK / 留 SSID */
    t_begin("wifisetup: 认证失败回密码页、清 PSK、SSID 保留、可重输");

    t_eq_int(app_wifisetup_key('z'), APP_OK, "输入 z");
    t_eq_int(app_wifisetup_key(WIFI_KEY_ENTER), APP_OK, "提交");
    t_eq_int(g_apply_calls, 2, "apply 第 2 次");
    t_eq_str(g_apply_psk, "z", "提交的 PSK=z");
    post_u8(EV_WIFI_CONNECT_RESULT, 1);
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_PASSWORD, "认证失败 → 回 PASSWORD");
    t_eq_str(app_wifisetup_target_ssid(), "home", "SSID 保留");
    t_eq_int(app_wifisetup_key(WIFI_KEY_ENTER), APP_OK, "不重输直接再按确定");
    t_eq_int(g_apply_calls, 3, "apply 第 3 次");
    t_eq_str(g_apply_psk, "", "PSK 已清空（再提交为空串）");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_CONNECTING, "空密码提交也进入 CONNECTING");
    post_u8(EV_WIFI_CONNECT_RESULT, 1);
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_PASSWORD, "再次认证失败仍回 PASSWORD");

    /* ------------------------------------------- G apply 失败 → 留密码页 + 通知 UI */
    t_begin("wifisetup: net_apply_wifi 拒绝 → 留密码页并通知 UI");

    g_apply_err = APP_ERR_WIFI;
    t_eq_int(app_wifisetup_key(WIFI_KEY_ENTER), APP_ERR_WIFI, "apply 失败返回错误码");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_PASSWORD, "失败后仍在密码页");
    t_eq_int(g_qcnt, 1, "发了 1 条失败事件给 UI");
    t_true(q_peek() != NULL && q_peek()->id == EV_WIFI_CONNECT_RESULT, "事件是 CONNECT_RESULT");
    t_eq_int((long)(q_peek() ? q_peek()->p.raw[0] : 0), 1, "按认证失败类通知（清密码重输）");
    t_eq_int(g_apply_calls, 4, "第 4 次 apply");
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_PASSWORD, "事件回灌仍幂等在密码页");

    /* ------------------------------------------- H EV_NET_UP 收敛 */
    t_begin("wifisetup: EV_NET_UP 收敛 → CONNECTED → 发 EV_WIFI_CLOSE");

    g_apply_err = APP_OK;
    t_eq_int(app_wifisetup_key('p'), APP_OK, "输入 p");
    t_eq_int(app_wifisetup_key(WIFI_KEY_ENTER), APP_OK, "提交");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_CONNECTING, "CONNECTING");
    post_simple(EV_NET_UP);
    dispatch_one();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_CONNECTED, "NET_UP → CONNECTED");
    t_true(q_peek() != NULL && q_peek()->id == EV_WIFI_CLOSE, "发出 EV_WIFI_CLOSE");
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_IDLE, "EV_WIFI_CLOSE → IDLE");
    t_eq_str(app_wifisetup_target_ssid(), "", "退出后清空 SSID");
    t_true(!g_timer.running, "退出后 timer 已停");

    /* ------------------------------------------- I PSK 63 字符上限 */
    t_begin("wifisetup: PSK 63 字符上限");

    reset_all();
    to_list();
    t_eq_int(app_wifisetup_select(0), APP_OK, "选 home");
    for (int i = 0; i < 70; i++) {
        (void)app_wifisetup_key('a');
    }
    t_eq_int(app_wifisetup_key(WIFI_KEY_ENTER), APP_OK, "提交 70 次输入");
    t_eq_int((long)strlen(g_apply_psk), 63, "PSK 截断在 63 字符");

    /* ------------------------------------------- J 空结果 / 重扫 */
    t_begin("wifisetup: 空结果发事件，重扫入口（EV_UI_WIFI_OPEN）可再次扫描");

    reset_all();
    g_state.paired = true;
    post_simple(EV_UI_WIFI_OPEN);
    dispatch_all();
    g_ap_n = 0;
    g_scan_state = NET_WIFI_SCAN_DONE;
    advance_ms(100);
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_SCAN_EMPTY, "0 条 → SCAN_EMPTY");
    t_eq_int(g_qcnt, 1, "已投递 1 条 EV_WIFI_SCAN_FAILED");
    t_true(q_peek() != NULL && q_peek()->id == EV_WIFI_SCAN_FAILED, "事件 id=SCAN_FAILED");
    t_eq_int((long)(q_peek() ? q_peek()->p.raw[0] : 255), 0, "class=0（无 AP）");
    t_true(!g_timer.running, "空结果后轮询停止");
    dispatch_all();
    t_true(app_wifisetup_active(), "SCAN_EMPTY 仍算 active（覆盖页不退出）");

    /* 「再扫一次」按钮 → EV_UI_WIFI_OPEN（复用既有事件，不新增） */
    post_simple(EV_UI_WIFI_OPEN);
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_SCANNING, "重扫 → SCANNING");
    t_eq_int(g_scan_starts, 2, "scan_start 第 2 次");
    scan_ready();
    advance_ms(100);
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_LIST, "重扫完成 → LIST");
    t_eq_int(app_wifisetup_scan_count(), 2, "新列表 2 条");

    /* ------------------------------------------- K 驱动拒绝 */
    t_begin("wifisetup: 驱动拒绝 → SCAN_FAILED；ref 槽满下一拍重发");

    reset_all();
    g_state.paired = true;
    g_scan_err = APP_ERR_WIFI;
    t_eq_int(app_wifisetup_begin_scan(), APP_ERR_WIFI, "begin_scan 透传 APP_ERR_WIFI");
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_SCAN_FAILED, "→ SCAN_FAILED");
    t_eq_int(g_qcnt, 0, "begin_scan 本身不投事件（由 EV 回调路径负责）");

    reset_all();
    to_list();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_LIST, "前置 LIST");

    reset_all();
    g_state.paired = true;
    post_simple(EV_UI_WIFI_OPEN);
    dispatch_all();
    scan_ready();
    g_ref_busy = 1;
    advance_ms(100);
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_LIST, "ref 满：仍 LIST");
    t_eq_int(g_qcnt, 0, "ref 满：本次未投递");
    t_eq_int(app_wifisetup_scan_count(), 2, "ref 满：表未被清（下一拍还要用）");
    g_ref_busy = 0;
    advance_ms(100);
    t_eq_int(g_qcnt, 1, "下一拍成功投递");
    t_true(!g_timer.running, "投递成功后轮询停止");

    /* ------------------------------------------- L 任意状态退出 */
    t_begin("wifisetup: EV_WIFI_CLOSE → cancel");

    reset_all();
    to_list();
    t_eq_int(app_wifisetup_select(0), APP_OK, "选网进密码页");
    (void)app_wifisetup_key('x');
    post_simple(EV_WIFI_CLOSE);
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_IDLE, "CLOSE → IDLE");
    t_eq_str(app_wifisetup_target_ssid(), "", "CLOSE 清 SSID");
    t_true(!g_timer.running, "CLOSE 停 timer");

    /* ------------------------------------------- M 扫描中退出也要停 */
    reset_all();
    g_state.paired = true;
    post_simple(EV_UI_WIFI_OPEN);
    dispatch_all();
    t_true(g_timer.running, "SCANNING 时轮询在跑");
    post_simple(EV_WIFI_CLOSE);
    dispatch_all();
    t_eq_int(app_wifisetup_state(), APP_WIFISETUP_ST_IDLE, "SCANNING 中 CLOSE → IDLE");
    t_true(!g_timer.running, "SCANNING 中 CLOSE 停 timer");

    return t_summary();
}
