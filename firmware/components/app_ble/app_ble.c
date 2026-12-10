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
#include "ble_frag.h"   /* 分片判据纯逻辑：host 单测穷举，不依赖 NimBLE */
#include "cred_body.h"  /* 凭据体切分（可选第三段 base_url）：同上，纯逻辑 */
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
/* 9f7d0025：绑定凭据写入口（device_id\0device_secret）。
 * 与 CRED(0022) 分开而不是复用：两者目标完全不同（连哪个网 vs 归哪个家庭），
 * 混在一个特征里，一旦手机端拼错段，设备会拿 secret 当 SSID 写进 NVS。 */
static const ble_uuid128_t s_bind_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x2c, 0x3a, 0x6f, 0x8b, 0x8d, 0x9f,
    0x6b, 0x4f, 0x5a, 0x3d, 0x25, 0x00, 0x7d, 0x9f);
/* 9f7d0026：绑定 nonce（16B ASCII hex）独立短特征。
 * 为什么不放 INFO 里：加了 "n":"16hex" 后 INFO 达 67B，超过微信单次 BLE 帧
 * （iOS 20B / 安卓 MTU64→61B），小程序只拿第一帧，nonce 在尾部必被切掉 →
 * 降级 6 位码 → 未配网设备 claim 失败（真机 2026-12-10 踩过）。
 * 16B 在任何 MTU 下都单帧必达，且近场可读的安全性与 INFO 完全相同。 */
static const ble_uuid128_t s_nonce_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x2c, 0x3a, 0x6f, 0x8b, 0x8d, 0x9f,
    0x6b, 0x4f, 0x5a, 0x3d, 0x26, 0x00, 0x7d, 0x9f);

/* 特征读写用 attr_handle 区分（NimBLE 回调直接给属性句柄，最可靠）。
 * 早先用 arg 传指针区分，但取值写成了 (int)(intptr_t)arg —— 取的是指针地址值
 * 而非其所指的值，which 永不等于枚举 → WRITE 一律回 BLE_ATT_ERR_UNLIKELY(0x0F)，
 * 微信译成 10008「Unlikely error」。 */

/* 凭据分片缓冲：SSID(32) + '\0' + PSK(63) + 长度字节 */
#define CRED_CAP (PROV_SSID_MAX + 1 + PROV_PSK_MAX + 1)
/* 绑定凭据缓冲：device_id(36) + '\0' + secret(dsec_ + 43) + 余量 */
#define BIND_CAP 96

static char     s_name[24];
static uint16_t s_h_info;
static uint16_t s_h_cred;
static uint16_t s_h_status;
static uint16_t s_h_pair;
static uint16_t s_h_bind;
static uint16_t s_h_nonce;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;

/* 分片会话：v1 `[总长][body...]` 与 v2 `[A5][seq][total][body 片]` 共用同一拼装器。
 * 老代码用两个裸计数变量，丢一片就只能等超时重试整包；现在每片都有 ACK。 */
static ble_frag_t s_cred_frag;
static ble_frag_t s_bind_frag;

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

/**
 * v2 分片 ACK：3 字节 [0xA5][seq][code] 走 STATUS 通知。
 *
 * 不新增 GATT 特征：每加一个 notify 特征，iOS 微信的 ATT 句柄表就整体位移一次，
 * 而它缓存旧句柄的表现是 10008 —— 这个坑在 INFO 补 NOTIFY 时已经踩过。
 * 手机侧按首字节 0xA5 与既有 2 字节 [stage, code] 区分，页面 onStatus 也会过滤。
 * code=0xFF 表示 v1 会话（老固件/老小程序），不回 ACK。
 */
/** 诊断注入：下一次匹配 seq 的 ACK 不发（-1 = 关闭）。见 app_ble_drop_ack() */
static int8_t s_ack_drop_seq = -1;

void app_ble_drop_ack(int seq)
{
    s_ack_drop_seq = (seq < 0 || seq > 0xFF) ? -1 : (int8_t)seq;
}

static void frag_ack_notify(uint8_t seq, uint8_t code)
{
    if (code == 0xFF || s_conn == BLE_HS_CONN_HANDLE_NONE || s_h_status == 0) {
        return;
    }
    if (s_ack_drop_seq >= 0 && (uint8_t)s_ack_drop_seq == seq) {
        /* 一次生效：重传那片就能拿到 DUP，正好验证手机侧「超时→重传→幂等确认」 */
        s_ack_drop_seq = -1;
        APP_LOGW(TAG, "ack_drop", "seq=%u code=%u（诊断注入，本次不回 ACK）",
                 (unsigned)seq, (unsigned)code);
        return;
    }
    const uint8_t frame[3] = { BLE_FRAG_MAGIC, seq, code };
    struct os_mbuf *om = ble_hs_mbuf_from_flat(frame, sizeof(frame));
    if (om == NULL) {
        return;
    }
    (void)ble_gatts_notify_custom(s_conn, s_h_status, om);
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
    uint8_t seq = 0;
    uint8_t code = 0xFF;
    const ble_frag_rc_t rc = ble_frag_feed(&s_cred_frag, p, n, CRED_CAP, &seq, &code);
    frag_ack_notify(seq, code);

    if (rc == BLE_FRAG_NEED_MORE || rc == BLE_FRAG_DUP || rc == BLE_FRAG_OUT_OF_ORDER) {
        return;
    }
    if (rc == BLE_FRAG_BAD) {
        APP_LOGW(TAG, "cred_bad_frag", "seq=%u ack=%u", (unsigned)seq, (unsigned)code);
        status_set(APP_BLE_STAGE_IDLE, APP_BLE_CODE_BAD_CRED);
        ble_frag_reset(&s_cred_frag);
        return;
    }

    /* 收齐：body 结构 = SSID\0PSK[\0BASE_URL]，切分规则全在 cred_body.c */
    uint8_t *body = s_cred_frag.buf;
    const uint16_t body_len = s_cred_frag.total;
    cred_body_t cb;
    if (!cred_body_parse((char *)body, body_len, &cb)) {
        APP_LOGW(TAG, "cred_no_sep", "len=%u", (unsigned)body_len);
        status_set(APP_BLE_STAGE_IDLE, APP_BLE_CODE_BAD_CRED);
        ble_frag_reset(&s_cred_frag);
        return;
    }

    const app_err_t err = net_apply_wifi(cb.ssid, cb.psk);
    APP_LOGI(TAG, "cred", "ssid_len=%u psk_len=%u err=%d",
             (unsigned)strlen(cb.ssid), (unsigned)strlen(cb.psk), (int)err);

    /* 第三段：接口基址。老固件按 C 字符串读 PSK，读完第二个 NUL 就停，
     * 所以这段对老固件不可见；新固件在这里把它落到 NVS，IP 漂移后
     * 用户重新配一次网即可自愈（见 cred_body.h 的文件头）。 */
    if (cb.base_url != NULL) {
        const app_err_t uerr = net_set_base_url(cb.base_url);
        APP_LOGI(TAG, "cred_base_url", "url=%s err=%d", cb.base_url, (int)uerr);
    }

    ble_frag_reset(&s_cred_frag);

    status_set(err == APP_OK ? APP_BLE_STAGE_CRED_OK : APP_BLE_STAGE_IDLE,
               err == APP_OK ? APP_BLE_CODE_OK : APP_BLE_CODE_BAD_CRED);
}

/**
 * 绑定凭据分片拼接：`[总长 u8]device_id\0device_secret`。
 *
 * 与 CRED 同一套分片协议（首片带总长、后续按序拼回），原因也一样：iOS 微信单次写
 * 只有 20 字节，36 字节 uuid + 48 字节 secret 必须切 5 片以上。设备侧必须收齐再拆，
 * 否则「半个 secret」会被当成合法凭据写进 NVS —— 那台机器从此再也换不到令牌。
 *
 * 收齐后**不重启**：此刻设备可能一张 Wi-Fi 都没配，重启会打断紧接着的配网写入。
 * 回收蓝牙的时机交给 app_main 的 on_net_up（拿到 IP 且已绑定才重启）。
 */
static void bind_append(const uint8_t *p, uint16_t n)
{
    if (n == 0) {
        return;
    }
    uint8_t seq = 0;
    uint8_t code = 0xFF;
    const ble_frag_rc_t rc = ble_frag_feed(&s_bind_frag, p, n, BIND_CAP, &seq, &code);
    frag_ack_notify(seq, code);

    if (rc == BLE_FRAG_NEED_MORE || rc == BLE_FRAG_DUP || rc == BLE_FRAG_OUT_OF_ORDER) {
        return;
    }
    if (rc == BLE_FRAG_BAD) {
        APP_LOGW(TAG, "bind_bad_frag", "seq=%u ack=%u", (unsigned)seq, (unsigned)code);
        status_set(APP_BLE_STAGE_IDLE, APP_BLE_CODE_BAD_CRED);
        ble_frag_reset(&s_bind_frag);
        return;
    }

    uint8_t *body = s_bind_frag.buf;
    const uint16_t body_len = s_bind_frag.total;
    uint16_t sep = 0;
    while (sep < body_len && body[sep] != 0) {
        sep++;
    }
    if (sep == 0 || sep >= body_len) {
        APP_LOGW(TAG, "bind_no_sep", "len=%u", (unsigned)body_len);
        status_set(APP_BLE_STAGE_IDLE, APP_BLE_CODE_BAD_CRED);
        ble_frag_reset(&s_bind_frag);
        return;
    }

    body[body_len] = '\0'; /* 保证 secret 以 NUL 结尾 */
    const char *id  = (const char *)body;
    const char *sec = (const char *)body + sep + 1;

    /* device_id 必须是 36 字符 uuid。分段写丢一片时也可能凑出 36 字节的
     * 随机串，但至少能挡住「把 secret 段写进 id 段」这类拼装错误 —— 那种
     * 凭据一旦落 NVS，设备永久换不到令牌，用户只能跑来恢复出厂。 */
    if (sep != 36 || sec[0] == '\0') {
        APP_LOGW(TAG, "bind_bad_id", "len=%u sec_len=%u",
                 (unsigned)sep, (unsigned)strlen(sec));
        status_set(APP_BLE_STAGE_IDLE, APP_BLE_CODE_BAD_CRED);
        ble_frag_reset(&s_bind_frag);
        return;
    }

    const app_err_t err = net_set_credentials(id, sec);
    APP_LOGI(TAG, "bind", "id_len=%u sec_len=%u err=%d",
             (unsigned)sep, (unsigned)strlen(sec), (int)err);

    ble_frag_reset(&s_bind_frag);

    status_set(err == APP_OK ? APP_BLE_STAGE_BOUND : APP_BLE_STAGE_IDLE,
               err == APP_OK ? APP_BLE_CODE_OK : APP_BLE_CODE_BAD_CRED);

    /* 凭据落盘成功后要不要立刻重启，分两种情况（真机踩过第二种卡死）：
     *
     * - 未配网设备：手机看到 BOUND 后还要继续写 Wi-Fi，此刻重启会打断写入，
     *   所以只回状态，等拿到 IP 由 on_net_up 回收蓝牙（走 APP_TASK_PAIR_REBOOT）。
     *
     * - 已配网设备（wifi=1、paired=0，例如解绑后重新绑定）：凭据写进来时设备
     *   早就联着网，不会再有新 EV_NET_UP，只回状态的话屏会永远卡在配对码页，
     *   用户只能手动断电重启。补投 EV_PAIR_BOUND 让它走既有的重启链——这条事件
     *   的语义就是「已经拿到凭据」，与 app_pair 在 claim 成功时投的完全是同一件事，
     *   订阅者（ui_model 清场 / photo 恢复 / voice / main 重启）的反应也都正确。 */
    if (err == APP_OK && net_has_wifi()) {
        app_event_t bound = {0};
        bound.id = EV_PAIR_BOUND;
        const app_err_t perr = app_event_post(&bound);
        APP_LOGI(TAG, "bind_bound_post", "err=%d", (int)perr);
    }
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
    /* nonce 不再塞进 INFO：加了 "n":"16hex" 后整串 67B，超过微信单次 BLE 帧
     * （iOS 20B / 安卓 MTU 64 → 61B），尾部 nonce 被切 → 小程序降级 6 位码。
     * 改由独立 16B 短特征 (0026) 提供，单帧必达。INFO 回到 45B 的历史可用长度。 */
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
    (void)arg;

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if (attr_handle == s_h_info) {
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
        if (attr_handle == s_h_nonce) {
            /* 16B ASCII hex，任何 MTU 单帧必达；不 notify，read 一次就够。 */
            app_state_t snap;
            const char *nonce = (app_state_get(&snap) == APP_OK) ? snap.bind_nonce : "";
            APP_LOGI(TAG, "nonce_read", "len=%u", (unsigned)strlen(nonce));
            return (os_mbuf_append(ctxt->om, nonce, (uint16_t)strlen(nonce)) == 0)
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (attr_handle == s_h_status) {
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
        if (attr_handle == s_h_cred) {
            /* 诊断：真机 iOS 微信写凭据 10008 时字节根本不出手机，串口必须能区分
             * 「手机没发」和「固件收到但拼错」——前者这里一条都没有。 */
            APP_LOGI(TAG, "cred_write", "len=%u", (unsigned)len);
            cred_append(tmp, len);
        } else if (attr_handle == s_h_pair) {
            APP_LOGI(TAG, "pair_write", "len=%u", (unsigned)len);
            pair_write(tmp, len);
        } else if (attr_handle == s_h_bind) {
            APP_LOGI(TAG, "bind_write", "len=%u", (unsigned)len);
            bind_append(tmp, len);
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
                /* READ 之外必须带 NOTIFY：iOS 微信对只读特征的 read 结果可能不上报 */
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_info,
            },
            {
                /* 绑定 nonce：16B ASCII hex，独立短特征。
                 * 不放 INFO 是因为 INFO 含 sn 后已 45B，追加 nonce 变 67B，
                 * 超过微信单次 BLE 帧 → 尾部被切 → 小程序误判老固件降级 6 位码。 */
                .uuid = &s_nonce_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_READ,
                .val_handle = &s_h_nonce,
            },
            {
                /* 带响应与不带响应都要开：微信 writeBLECharacteristicValue
                 * 走的是带响应写，而部分安卓机在长包时会降级成 no-rsp */
                .uuid = &s_cred_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_h_cred,
            },
            {
                .uuid = &s_status_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_status,
            },
            {
                .uuid = &s_pair_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_h_pair,
            },
            {
                /* 绑定凭据：手机在 bind-by-qr 拿到 device_secret 后写进来。
                 * 与 PAIR 同一条「收齐再拆」的规矩，只是内容不同。 */
                .uuid = &s_bind_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_h_bind,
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
            /* 新连接必须开新会话：否则上一台手机写到一半的半片会拼进这次的凭据 */
            ble_frag_reset(&s_cred_frag);
            ble_frag_reset(&s_bind_frag);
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
        ble_frag_reset(&s_cred_frag);
        ble_frag_reset(&s_bind_frag);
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
