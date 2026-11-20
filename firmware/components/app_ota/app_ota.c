/**
 * app_ota.c — 升级端口实现（判定与编排在 ota_sm.c）
 *
 * 这一层只做四件事，任何一项判断都不写在这里：
 *   1. 用 app_net 取清单 / 取分片（Range 必须带，200 即视为对方忽略 Range）
 *   2. 用 esp_ota_* 顺序写槽（**不能回退**，所以重来只能 abort + begin）
 *   3. 增量算 sha256，供状态机在 esp_ota_end **之前**比对
 *   4. NVS 记一个"有一版待确认"标记，用于开机确认与回滚判定
 *
 * 为什么标记要落 NVS：确认流程跨越一次重启。新镜像起来时不知道自己是"刚升级来的"
 * 还是"一直跑着的老镜像"，唯一可靠的线索是自己在 begin 之前写下的那一位。
 * 这一位也让"回滚发生了"这件事可被**旧镜像**发现（旧镜像自己不会收到任何通知）。
 */
#include "app_ota.h"

#include <stdio.h>
#include <string.h>

#include "app_core.h"
#include "app_net.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ota_manifest.h"
#include "ota_sm.h"

static const char *TAG = "app_ota";

#define OTA_NVS_NS   "ota"
#define OTA_NVS_KEY  "pending"
#define OTA_MANIFEST_URL_MAX 192U
#define OTA_WAKE_MAX_MS (60U * 1000U) /* 最长睡 60s：足够省电，又能及时刷环境 */

static ota_sm_t          s_sm;
static ota_ports_t       s_ports;
static const esp_partition_t *s_part;
static esp_ota_handle_t  s_handle;
static bool              s_handle_open;
/* 摘要走 PSA：IDF v6 起 mbedTLS 4.x 已移除 `mbedtls/sha256.h` 的旧接口，
 * 只剩 private 头（不该直接用）和 PSA。这里只需要增量 SHA-256，PSA 的原语刚好够。 */
static psa_hash_operation_t s_sha;
static bool                 s_sha_open;
static app_http_resp_t   s_chunk;   /* 当前分片的响应体，write 之后释放 */
static bool              s_busy;    /* 供语音域读；只在任务里写 */
static bool              s_ever_online;
static bool              s_confirm_pending; /* 本次启动需要给出"确认/回滚"结论 */
static bool              s_ready_reboot;
/* 「催一下」只在任务里生效：next_check_ms 归任务写，事件任务直接改它就是数据竞争 */
static volatile bool     s_kick;
static uint32_t          s_boot_ms;

/* ---------------------------------------------------------------- NVS 标记 */

static bool nvs_pending_get(void)
{
    nvs_handle_t h;
    bool on = false;
    if (nvs_open(OTA_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t b = 0;
        if (nvs_get_u8(h, OTA_NVS_KEY, &b) == ESP_OK && b != 0U) {
            on = true;
        }
        nvs_close(h);
    }
    return on;
}

static void nvs_pending_set(bool on)
{
    nvs_handle_t h;
    if (nvs_open(OTA_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        APP_LOGW(TAG, "nvs_open_fail", "ns=%s", OTA_NVS_NS);
        return;
    }
    (void)nvs_set_u8(h, OTA_NVS_KEY, on ? 1U : 0U);
    (void)nvs_commit(h);
    nvs_close(h);
}

/* ---------------------------------------------------------------- 事件 */

static void post_u32(app_event_id_t id, uint32_t v)
{
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    ev.len = (uint16_t)sizeof(v);
    ev.p.u32 = v;
    (void)app_event_post(&ev);
}

/**
 * 这次失败该不该让用户看见。
 *
 * 后台检查阶段的失败（清单拉不到 / 格式不对 / 服务端版本不比当前新 / 太大）
 * 用户无从处理；它们只在日志里出现。分界线是「有没有真的动过 flash」：
 * 从 RANGE 起（含）都是写入或校验阶段的事故，那时的失败等于「这台机器升级没成功」，
 * 必须让用户知道；之前的都只是「这次没升」。
 */
static bool fail_is_visible(uint32_t value)
{
    switch ((ota_fail_t)value) {
    case OTA_FAIL_RANGE:
    case OTA_FAIL_OVERRUN:
    case OTA_FAIL_DIGEST:
    case OTA_FAIL_IMAGE:
    case OTA_FAIL_DEADLINE:
    case OTA_FAIL_GAVE_UP:
        return true;
    default:
        return false;
    }
}

static void post_raw0(app_event_id_t id, uint8_t v)
{
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    ev.len = 1U;
    ev.p.raw[0] = v;
    (void)app_event_post(&ev);
}

static void p_emit(void *user, ota_signal_t sig, uint32_t value)
{
    (void)user;
    switch (sig) {
    case OTA_SIG_AVAILABLE:
        APP_LOGI(TAG, "available", "version_code=%lu", (unsigned long)value);
        post_u32(EV_OTA_AVAILABLE, value);
        break;
    case OTA_SIG_PROGRESS:
        post_u32(EV_OTA_PROGRESS, value);
        break;
    case OTA_SIG_FAILED:
        APP_LOGW(TAG, "failed", "reason=%lu", (unsigned long)value);
        /* 只有「真的试图升级但没成功」才值得抢占屏幕。后台检查阶段的失败
         * （清单拉不到 / 格式不对 / 服务端写的版本比当前旧 / 太大）用户无从处理，
         * 上屏只会变成一块永久的「升级失败」—— 实测开机时它赶在联网之前触发
         * （reason=NET），整机就停在故障页不再变化。 */
        if (fail_is_visible(value)) {
            post_raw0(EV_OTA_FAILED, (uint8_t)value);
        }
        break;
    case OTA_SIG_READY:
        APP_LOGI(TAG, "ready", "version_code=%lu", (unsigned long)value);
        post_u32(EV_OTA_PROGRESS, 100U);
        s_ready_reboot = true;
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- 端口：清单 */

static ota_result_t p_manifest(void *user, ota_manifest_t *out)
{
    (void)user;

    char url[OTA_MANIFEST_URL_MAX];
    const esp_app_desc_t *desc = esp_app_get_description();
    snprintf(url, sizeof(url), "%s/v1/ota/manifest?version_code=%lu&version=%s",
             net_base_url(), (unsigned long)s_sm.cur_version_code,
             (desc != NULL) ? desc->version : "?");

    app_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.url = url;
    req.auth_scheme = "Device"; /* 清单属于设备接口：要鉴权，且按 device 分桶 */
    req.timeout_ms = 8000U;

    app_http_resp_t resp;
    /* 只试一次：状态机自己会退避，这里再叠一层重试会让"退避曲线"名不副实 */
    const app_err_t err = http_request(&req, &resp);
    const int status = resp.status;

    if (err != APP_OK) {
        http_resp_free(&resp);
        return (status == 404 || status == 403) ? OTA_RES_FATAL : OTA_RES_RETRY;
    }
    if (status == 204 || resp.len == 0U || resp.buf == NULL) {
        /* 「已是最新」是常态，不是错误 */
        http_resp_free(&resp);
        return OTA_RES_NONE;
    }
    if (status != 200) {
        http_resp_free(&resp);
        return (status == 404 || status == 403) ? OTA_RES_FATAL : OTA_RES_RETRY;
    }

    const app_err_t perr = ota_manifest_parse((const char *)resp.buf, resp.len, out);
    http_resp_free(&resp);
    return (perr == APP_OK) ? OTA_RES_OK : OTA_RES_FATAL;
}

/* ---------------------------------------------------------------- 端口：写槽 */

static void drop_chunk(void)
{
    http_resp_free(&s_chunk);
    memset(&s_chunk, 0, sizeof(s_chunk));
}

static ota_result_t p_begin(void *user)
{
    (void)user;
    drop_chunk();

    s_part = esp_ota_get_next_update_partition(NULL);
    if (s_part == NULL) {
        APP_LOGE(TAG, "no_slot", "reason=no_ota_partition");
        return OTA_RES_FATAL;
    }
    s_sm.slot_bytes = s_part->size;

    /* 先落"待确认"标记再动槽：顺序反过来的话，掉电正好落在两者之间就会出现
     * "已经写了槽但没标记"，那一版永远得不到确认，下次开机会被静默回滚。 */
    nvs_pending_set(true);

    const esp_err_t e = esp_ota_begin(s_part, s_sm.m.size, &s_handle);
    s_handle_open = (e == ESP_OK);
    if (e != ESP_OK) {
        APP_LOGE(TAG, "begin_fail", "err=%d size=%lu", (int)e, (unsigned long)s_sm.m.size);
        nvs_pending_set(false);
        return (e == ESP_ERR_INVALID_SIZE || e == ESP_ERR_NOT_SUPPORTED) ? OTA_RES_FATAL
                                                                        : OTA_RES_RETRY;
    }

    /* PSA_HASH_OPERATION_INIT 在 C 里只能用于定义，重开一次得手动清零 */
    memset(&s_sha, 0, sizeof(s_sha));
    if (psa_hash_setup(&s_sha, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        APP_LOGE(TAG, "sha_setup_fail", "reason=psa");
        (void)esp_ota_abort(s_handle);
        s_handle_open = false;
        nvs_pending_set(false);
        return OTA_RES_FATAL;
    }
    s_sha_open = true;
    return OTA_RES_OK;
}

static ota_result_t p_chunk(void *user, uint32_t offset, uint32_t want, ota_chunk_t *out)
{
    (void)user;
    drop_chunk();

    char range[48];
    snprintf(range, sizeof(range), "bytes=%lu-%lu", (unsigned long)offset,
             (unsigned long)(offset + want - 1U));

    app_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.url = s_sm.m.url; /* CDN / 预签名地址，不鉴权 */
    req.range = range;
    req.timeout_ms = 20000U;

    const app_err_t err = http_request(&req, &s_chunk);
    const int status = s_chunk.status;

    /* 关键判据：带了 Range 却回 200，说明对方忽略了它，已写字节必须作废。
     * 这里必须**先看状态码再看 err** —— 整份镜像会撑爆 64KB 响应缓冲，
     * err 会变成 NO_MEM，但状态码已经把真相告诉我们了。 */
    if (status == 200 || status == 416) {
        drop_chunk();
        APP_LOGW(TAG, "range_ignored", "status=%d off=%lu", status, (unsigned long)offset);
        return OTA_RES_RANGE;
    }
    if (err != APP_OK) {
        drop_chunk();
        return (status == 404 || status == 403) ? OTA_RES_FATAL : OTA_RES_RETRY;
    }
    if (status != 206) {
        drop_chunk();
        APP_LOGW(TAG, "chunk_status", "status=%d", status);
        return (status == 404 || status == 403) ? OTA_RES_FATAL : OTA_RES_RETRY;
    }
    if (s_chunk.len == 0U || s_chunk.buf == NULL) {
        drop_chunk();
        return OTA_RES_RETRY;
    }

    out->buf = s_chunk.buf;
    out->len = (uint32_t)s_chunk.len;
    return OTA_RES_OK;
}

static ota_result_t p_write(void *user, const uint8_t *buf, uint32_t len)
{
    (void)user;
    if (!s_handle_open) {
        drop_chunk();
        return OTA_RES_FATAL;
    }
    const esp_err_t e = esp_ota_write(s_handle, buf, len);
    if (e != ESP_OK) {
        drop_chunk();
        APP_LOGE(TAG, "write_fail", "err=%d len=%lu", (int)e, (unsigned long)len);
        return OTA_RES_FATAL;
    }
    if (s_sha_open) {
        (void)psa_hash_update(&s_sha, buf, len);
    }
    drop_chunk();
    return OTA_RES_OK;
}

static ota_result_t p_digest(void *user, char out_hex[OTA_SHA256_HEX + 1])
{
    (void)user;
    static const char k_hex[] = "0123456789abcdef";
    uint8_t d[32];
    size_t  dlen = 0;
    if (!s_sha_open) {
        return OTA_RES_FATAL;
    }
    const psa_status_t ps = psa_hash_finish(&s_sha, d, sizeof(d), &dlen);
    s_sha_open = false;
    if (ps != PSA_SUCCESS || dlen != sizeof(d)) {
        APP_LOGE(TAG, "sha_finish_fail", "psa=%d len=%u", (int)ps, (unsigned)dlen);
        return OTA_RES_FATAL;
    }
    for (size_t i = 0; i < sizeof(d); i++) {
        out_hex[i * 2U] = k_hex[d[i] >> 4];
        out_hex[i * 2U + 1U] = k_hex[d[i] & 0x0FU];
    }
    out_hex[OTA_SHA256_HEX] = '\0';
    return OTA_RES_OK;
}

static ota_result_t p_finish(void *user)
{
    (void)user;
    if (!s_handle_open) {
        return OTA_RES_FATAL;
    }
    esp_err_t e = esp_ota_end(s_handle);
    s_handle_open = false;
    if (e != ESP_OK) {
        APP_LOGE(TAG, "end_fail", "err=%d", (int)e);
        return OTA_RES_FATAL;
    }
    e = esp_ota_set_boot_partition(s_part);
    if (e != ESP_OK) {
        APP_LOGE(TAG, "set_boot_fail", "err=%d", (int)e);
        return OTA_RES_FATAL;
    }
    /* 走到这里新镜像还没被确认：标记保留，等它自己起来自检通过再清 */
    return OTA_RES_OK;
}

static void p_abort(void *user)
{
    (void)user;
    drop_chunk();
    if (s_sha_open) {
        (void)psa_hash_abort(&s_sha);
        s_sha_open = false;
    }
    if (s_handle_open) {
        /* esp_ota_end 之后再 abort 是无效操作，但容忍它 —— 宁可多调一次，
         * 也不要因为漏调把半截镜像留在槽里 */
        (void)esp_ota_abort(s_handle);
        s_handle_open = false;
    }
    /* 槽已作废，那一版永远不会被确认，标记必须清掉，否则下次开机会误判成"回滚" */
    nvs_pending_set(false);
}

/* ---------------------------------------------------------------- 开机确认 */

static bool ota_user_busy(void)
{
    app_state_t st;
    if (app_state_get(&st) != APP_OK) {
        return true;
    }
    return st.scene == SCENE_LISTENING || st.scene == SCENE_THINKING;
}

static void ota_confirm_tick(uint32_t now)
{
    const uint32_t uptime = now - s_boot_ms;

    /* 自检判据只看"新固件自己能不能工作"：
     *   - 能跑到这里 = 核心启动、任务表、事件总线都过了；
     *   - 本次启动没出现 panic / 看门狗复位。
     * 网络单独作为 ever_online 输入（不是自检的一部分）：断网是环境问题，
     * 不该让一个本身完好的固件被回滚 —— 那由 verdict 的 10 分钟兜底处理。
     * SD 卡也不进自检：卡坏了不是新固件的错，回滚也修不好它。 */
    app_state_t st;
    bool crashed = false;
    if (app_state_get(&st) == APP_OK) {
        crashed = (strcmp(st.reset_reason, "panic") == 0) ||
                  (strcmp(st.reset_reason, "task_wdt") == 0) ||
                  (strcmp(st.reset_reason, "int_wdt") == 0) ||
                  (strcmp(st.reset_reason, "wdt") == 0);
    }
    const ota_selftest_t selftest = crashed ? OTA_SELFTEST_FAIL : OTA_SELFTEST_OK;

    switch (ota_boot_verdict(true, selftest, s_ever_online, uptime)) {
    case OTA_BOOT_MARK_VALID:
        (void)esp_ota_mark_app_valid_cancel_rollback();
        nvs_pending_set(false);
        s_confirm_pending = false;
        APP_LOGI(TAG, "confirmed", "uptime_ms=%lu online=%d", (unsigned long)uptime,
                 (int)s_ever_online);
        break;
    case OTA_BOOT_ROLLBACK:
        APP_LOGW(TAG, "rollback", "reason=selftest_fail uptime_ms=%lu", (unsigned long)uptime);
        /* 主动重启才能触发 bootloader 回滚；带着坏固件等用户拔电是下策 */
        vTaskDelay(pdMS_TO_TICKS(1200));
        esp_restart();
        break;
    case OTA_BOOT_WAIT:
    case OTA_BOOT_NONE:
    default:
        break;
    }
}

/* ---------------------------------------------------------------- 任务 */

static void ota_task(void *arg)
{
    (void)arg;
    s_boot_ms = (uint32_t)(esp_timer_get_time() / 1000);

    for (;;) {
        const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        const bool online = net_is_online();
        if (online) {
            s_ever_online = true;
        }

        /* 前 5 秒不给结论：新镜像刚起来时 net/scene 都还没就位，
         * 这时候判"自检失败"会把一个正常固件回滚掉 */
        if (s_confirm_pending && (now - s_boot_ms) >= 5000U) {
            ota_confirm_tick(now);
        }

        if (s_ready_reboot) {
            /* 留一点时间让「100%」与日志落盘，然后重启进新镜像 */
            vTaskDelay(pdMS_TO_TICKS(1500));
            APP_LOGI(TAG, "reboot", "reason=ota_ready");
            esp_restart();
        }

        if (s_kick) {
            s_kick = false;
            ota_sm_kick(&s_sm, now);
        }

        ota_sm_set_env(&s_sm, online, ota_user_busy());

        uint32_t sleep_ms = 1000U;
        const ota_action_t act = ota_sm_next(&s_sm, now, &sleep_ms);
        s_busy = (act != OTA_ACT_WAIT);

        ota_result_t res = OTA_RES_OK;
        switch (act) {
        case OTA_ACT_MANIFEST:
            res = p_manifest(NULL, &s_sm.m);
            break;
        case OTA_ACT_BEGIN:
            res = p_begin(NULL);
            break;
        case OTA_ACT_CHUNK: {
            const uint32_t remain = s_sm.m.size - s_sm.written;
            const uint32_t want = (remain < OTA_CHUNK_BYTES) ? remain : OTA_CHUNK_BYTES;
            res = p_chunk(NULL, s_sm.written, want, &s_sm.chunk);
            break;
        }
        case OTA_ACT_WRITE:
            res = p_write(NULL, s_sm.chunk.buf, s_sm.chunk.len);
            break;
        case OTA_ACT_DIGEST:
            res = p_digest(NULL, s_sm.digest_hex);
            break;
        case OTA_ACT_FINISH:
            res = p_finish(NULL);
            break;
        case OTA_ACT_ABORT:
            p_abort(NULL);
            break;
        case OTA_ACT_READY:
        case OTA_ACT_WAIT:
        default:
            break;
        }

        if (act != OTA_ACT_WAIT && act != OTA_ACT_READY) {
            ota_sm_result(&s_sm, now, res);
        }
        s_busy = false;

        if (sleep_ms == 0U) {
            sleep_ms = 100U;
        }
        if (sleep_ms > OTA_WAKE_MAX_MS) {
            sleep_ms = OTA_WAKE_MAX_MS;
        }
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(sleep_ms));
    }
}

/* ---------------------------------------------------------------- 装配 */

/* 联网了就催一次：24h 的日检周期不该因为"刚好在断网时到期"而白等一天 */
static void ota_on_event(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev != NULL && ev->id == EV_NET_UP) {
        ota_check_now();
    }
}

app_err_t ota_init(void)
{
    s_boot_ms = (uint32_t)(esp_timer_get_time() / 1000);
    (void)psa_crypto_init();

    /* 分区不是 A/B 双槽就没有回滚可言：直接关闭升级，别做半套 */
    if (esp_ota_get_next_update_partition(NULL) == NULL) {
        APP_LOGW(TAG, "disabled", "reason=no_ota_slot");
        return APP_ERR_NOT_SUPPORTED;
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t   state = ESP_OTA_IMG_UNDEFINED;
    if (running != NULL) {
        (void)esp_ota_get_state_partition(running, &state);
    }

    const bool pending = nvs_pending_get();
    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        /* 刚升级上来：结论由 ota_confirm_tick 给 */
        s_confirm_pending = true;
        APP_LOGI(TAG, "boot", "state=pending_verify");
    } else if (pending) {
        /* 有"待确认"标记但当前镜像不是待确认态 → 上一次升级已经回滚了。
         * 这是**旧镜像**唯一能知道「刚才那次升级失败」的途径：新镜像没有机会上报。 */
        nvs_pending_set(false);
        APP_LOGW(TAG, "boot", "state=rolled_back");
        post_raw0(EV_OTA_ROLLED_BACK, (uint8_t)OTA_FAIL_IMAGE);
    }

    memset(&s_chunk, 0, sizeof(s_chunk));
    s_ports.user = NULL;
    s_ports.manifest = p_manifest;
    s_ports.begin = p_begin;
    s_ports.chunk = p_chunk;
    s_ports.write = p_write;
    s_ports.digest = p_digest;
    s_ports.finish = p_finish;
    s_ports.abort = p_abort;
    s_ports.emit = p_emit;

    ota_sm_init(&s_sm, &s_ports);

    const esp_app_desc_t *desc = esp_app_get_description();
    s_sm.cur_version_code = (desc != NULL) ? ota_version_code_from_str(desc->version) : 0U;
    if (s_sm.cur_version_code == 0U) {
        /* 版本号解析不出来就不能比较大小，等于把"永远没有新版本"伪装成正常 */
        APP_LOGW(TAG, "disabled", "reason=bad_version ver=%s",
                 (desc != NULL) ? desc->version : "?");
        return APP_ERR_NOT_SUPPORTED;
    }
    if (running != NULL) {
        s_sm.slot_bytes = running->size;
    }

    APP_LOGI(TAG, "init", "cur=%lu confirm=%d", (unsigned long)s_sm.cur_version_code,
             (int)s_confirm_pending);

    if (app_event_subscribe(EV_NET_UP, ota_on_event, NULL) != APP_OK) {
        APP_LOGW(TAG, "subscribe_fail", "event=net_up");
    }

    if (app_task_create(APP_TASK_OTA, ota_task, NULL) != APP_OK) {
        return APP_ERR_INVALID_STATE;
    }
    return APP_OK;
}

bool ota_is_busy(void)
{
    return s_busy;
}

void ota_check_now(void)
{
    /* 跨任务只置一个标志，真正的 kick 由 ota 任务在自己的上下文里做：
     * next_check_ms 是任务私有状态，事件任务直接写它会竞争。 */
    s_kick = true;
    (void)app_task_notify(APP_TASK_OTA);
}

uint8_t ota_progress(void)
{
    return s_sm.pct;
}
