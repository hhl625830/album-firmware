/**
 * voice_uplink.c — 上行胶水：传输 → 分类 → 发事件
 *
 * 三条纪律（都在 .h 里写了理由，这里只列结论）：
 *   1. 本层不碰状态机 —— 时刻只有一个来源（调用方给的 now_ms）。
 *   2. 本层不决定文案 —— 只选事件 ID。
 *   3. 解析结果放**模块静态**而不是栈上：`voice_query_result_t` 有 ~350B
 *      （候选表 9×37 + 文本 96），而 voice 任务 8192 的栈这一段同时压着
 *      esp_http_client 的 TLS 握手（实测 4~6KB）。少 350B 栈就是少一档溢出风险。
 *      只有一个调用者（voice 任务），静态变量不存在竞争。
 */
#include "voice_uplink.h"

#include <stdio.h>
#include <string.h>

#include "esp_random.h"
#include "esp_timer.h"

#include "app_core.h"
#include "app_net.h"

#include "app_voice.h"
#include "voice_rec.h"

static const char *TAG = "voice_uplink";

/** 最近一次解析结果（见文件头第 3 条）。只在 voice 任务上下文里读写 */
static voice_query_result_t s_qr;

/* ------------------------------------------------------------------------- */
/* 幂等键                                                                     */
/* ------------------------------------------------------------------------- */

/**
 * 生成 uuid v4 形态的幂等键：`vq-` + 36 位。
 *
 * 为什么要是 uuid 形态：后端按 `Idempotency-Key` 落一张去重表，格式不合法的键会被
 * 当成"没有键"（各家的默认宽容度不同，别赌）。为什么带 `vq-` 前缀：日志里一眼能分辨
 * 是语音上行还是别的写接口，而 40 字节的 `APP_VOICE_IDEM_MAX` 正好装下 3+36+NUL。
 *
 * ★ 每轮一个、重试复用同一个 —— 这是幂等的唯一前提。复用就退化成两次独立 ASR
 * （白付一次钱），服务端的 409 去重也完全失效。
 *
 * 版本位与变体位必须按 v4 置上（`4xxx` / `8..bxxx`）：不带这两个位，键仍是随机字节，
 * 但任何按 RFC 4122 校验的中间件都会拒。
 */
static void make_idem_key(char *out, size_t cap)
{
    const uint32_t a = esp_random();
    const uint32_t b = esp_random();
    const uint32_t c = esp_random();
    const uint32_t d = esp_random();

    (void)snprintf(out, cap, "vq-%08x-%04x-4%03x-%04x-%04x%08x",
                   (unsigned)a,
                   (unsigned)((b >> 16) & 0xFFFFU),
                   (unsigned)(b & 0x0FFFU),
                   (unsigned)(((c >> 16) & 0x3FFFU) | 0x8000U),
                   (unsigned)(c & 0xFFFFU),
                   (unsigned)d);
}

/* ------------------------------------------------------------------------- */
/* 结论 → 事件                                                                */
/* ------------------------------------------------------------------------- */

static void post_ev(app_event_id_t id)
{
    app_event_t ev = { .id = id, .len = 0 };
    (void)app_event_post(&ev);
}

/**
 * 把结论落到事件上。
 *
 * 返回的 kind 可能与传入的不同：**唯一一种改写**是「句柄池满 → NOT_FOUND」。
 * 为什么改写而不是保持 MATCHED：调用方要据此决定驻留文案。停在 MATCHED 会让
 * app_voice 既不进驻留态也不发失败事件，屏上永远停在「正在查找」——
 * 而那条路的下一次唤醒还要等用户自己再喊一声。退化成「没有找到」是错的结论里
 * 代价最小的一种（用户会再说一遍，而这一遍多半能成）。
 */
static voice_qr_kind_t publish(voice_qr_kind_t kind)
{
    switch (kind) {
    case VQR_MATCHED:
    case VQR_DEGRADED: {
        const app_err_t err = app_search_publish_result(&s_qr.items);
        if (err != APP_OK) {
            APP_LOGE(TAG, "publish_fail", "err=%d count=%u kind=%s", (int)err,
                     (unsigned)s_qr.items.count, voice_query_kind_name(kind));
            (void)app_search_publish_not_found();
            return VQR_NOT_FOUND;
        }
        APP_LOGI(TAG, "publish_result", "kind=%s count=%u flags=0x%02x",
                 voice_query_kind_name(kind), (unsigned)s_qr.items.count,
                 (unsigned)s_qr.items.flags);
        return kind;
    }

    case VQR_NOT_FOUND:
        (void)app_search_publish_not_found();
        return kind;

    case VQR_ASR_EMPTY:
        /* PRD §6 #6「没听清 / 请再说一次」。**不发 NOT_FOUND** —— 那是另一句话，
         * 用户该做的动作也不同（换说法 vs 再说一遍） */
        post_ev(EV_VOICE_ERR_ASR);
        return kind;

    case VQR_BAD_RESP:
    case VQR_NET_FAIL:
    default:
        post_ev(EV_VOICE_ERR_NET);
        return VQR_NET_FAIL;
    }
}

/** 遥测：只记「已经有结论」的那部分，不记传输耗时（那是 uplink_ms，进日志） */
static void count_telemetry(voice_qr_kind_t kind, const voice_uplink_report_t *rep)
{
    if (kind == VQR_ASR_EMPTY) {
        app_state_counter_inc(STATE_COUNTER_ASR_EMPTY);
    }
    if (rep == NULL) {
        return;
    }
    /* 三个 SUM 计数器是「总和」，均值由 遥测侧 / 轮数 算。
     * 用累加而不是覆盖：读的人可能在任何时刻取快照，覆盖式只剩最后一轮 ——
     * 而那正是最没有统计意义的一轮 */
    if (rep->asr_ms > 0U) {
        app_state_counter_add(STATE_COUNTER_ASR_MS_SUM, rep->asr_ms);
    }
    if (rep->search_ms > 0U) {
        app_state_counter_add(STATE_COUNTER_SEARCH_MS_SUM, rep->search_ms);
    }
}

/* ------------------------------------------------------------------------- */
/* 对外                                                                       */
/* ------------------------------------------------------------------------- */

app_err_t voice_uplink_send(const uint8_t *wav, size_t wav_len, uint32_t audio_ms,
                            voice_uplink_report_t *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->kind = VQR_NET_FAIL;
    }
    if (wav == NULL || wav_len <= VOICE_REC_WAV_HEADER_BYTES) {
        APP_LOGE(TAG, "wav_bad", "len=%u", (unsigned)wav_len);
        return APP_ERR_INVALID_ARG;
    }

    char idem[APP_VOICE_IDEM_MAX];
    make_idem_key(idem, sizeof(idem));

    /* 清掉上一轮的结果：传输失败时 out->asr_ms 之类必须为 0，
     * 而不是上一轮的 620 —— 那种"残留遥测"会让均值看起来毫无变化 */
    memset(&s_qr, 0, sizeof(s_qr));

    app_http_resp_t rs = {0};
    const uint64_t  t0 = (uint64_t)esp_timer_get_time();

    const app_err_t nerr =
        net_voice_query(wav, wav_len, audio_ms, idem, APP_VOICE_UPLINK_TIMEOUT_MS, &rs);

    const uint32_t uplink_ms = (uint32_t)(((uint64_t)esp_timer_get_time() - t0) / 1000ULL);

    voice_qr_kind_t kind = VQR_NET_FAIL;
    if (nerr == APP_OK) {
        if (rs.status >= 200 && rs.status < 300 && rs.buf != NULL) {
            const app_err_t perr =
                voice_query_parse((const char *)rs.buf, rs.len, &s_qr);
            if (perr == APP_OK) {
                kind = s_qr.kind;
            } else {
                /* 200 但正文读不懂 = **契约漂移**，必须 ERROR 且带状态码与长度。
                 * 不能当成"没听清"：那会让"后端改了字段名"长期伪装成"用户网不好" */
                kind = VQR_BAD_RESP;
                APP_LOGE(TAG, "parse_fail", "err=%d status=%d len=%u head=%.32s", (int)perr,
                         rs.status, (unsigned)rs.len, (const char *)rs.buf);
            }
        } else {
            kind = voice_query_classify_status(rs.status);
            /* 400/413 是我方 bug（WAV 不合规 / 算错上限），单独一条 ERROR */
            if (kind == VQR_BAD_RESP) {
                APP_LOGE(TAG, "bad_req", "status=%d bytes=%u audio_ms=%u", rs.status,
                         (unsigned)wav_len, (unsigned)audio_ms);
            } else if (rs.status == 401 || rs.status == 403) {
                APP_LOGE(TAG, "auth", "status=%d paired=%d", rs.status, (int)net_is_paired());
            } else {
                APP_LOGW(TAG, "http_fail", "status=%d", rs.status);
            }
        }
    } else {
        kind = VQR_NET_FAIL;
        APP_LOGW(TAG, "transport_fail", "err=%d", (int)nerr);
    }
    http_resp_free(&rs);

    if (out != NULL) {
        out->kind      = kind;
        out->uplink_ms = uplink_ms;
        out->asr_ms    = s_qr.asr_ms;
        out->search_ms = s_qr.search_ms;
        out->total_ms  = s_qr.total_ms;
        out->count     = s_qr.items.count;
    }

    APP_LOGI(TAG, "uplink_done", "kind=%s wav=%u audio_ms=%u uplink=%ums asr=%ums search=%ums "
             "total=%ums text=%s",
             voice_query_kind_name(kind), (unsigned)wav_len, (unsigned)audio_ms,
             (unsigned)uplink_ms, (unsigned)s_qr.asr_ms, (unsigned)s_qr.search_ms,
             (unsigned)s_qr.total_ms, (s_qr.transcript[0] != '\0') ? s_qr.transcript : "-");

    count_telemetry(kind, out);

    const voice_qr_kind_t published = publish(kind);
    if (out != NULL) {
        out->kind = published;
    }
    return APP_OK;
}

app_err_t voice_uplink_submit_text(const char *text, voice_uplink_report_t *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->kind = VQR_NET_FAIL;
    }
    if (text == NULL || text[0] == '\0') {
        return APP_ERR_INVALID_ARG;
    }
    if (!net_is_online()) {
        post_ev(EV_VOICE_OFFLINE);
        return APP_OK;
    }

    const uint64_t t0 = (uint64_t)esp_timer_get_time();

    /* 与语音共用同一个校验器与同一张候选表：这是 A11「同语句的语音与文字结果同序」
     * 在设备侧唯一能保证的方式 —— 两边都调 net_search 的实现只有一个 */
    memset(&s_qr, 0, sizeof(s_qr));
    const app_err_t err = net_search(text, (uint8_t)APP_SEARCH_MAX, "text", &s_qr.items);
    const uint32_t  ms  = (uint32_t)(((uint64_t)esp_timer_get_time() - t0) / 1000ULL);

    voice_qr_kind_t kind;
    if (err == APP_ERR_NOT_FOUND) {
        kind = VQR_NOT_FOUND;
    } else if (err == APP_OK) {
        kind = ((s_qr.items.flags & APP_SEARCH_FLAG_DEGRADED) != 0U) ? VQR_DEGRADED : VQR_MATCHED;
    } else {
        kind = VQR_NET_FAIL;
        APP_LOGW(TAG, "text_fail", "err=%d", (int)err);
    }

    if (out != NULL) {
        out->kind      = kind;
        out->uplink_ms = ms;
        out->total_ms  = ms;
        out->search_ms = ms;
        out->count     = s_qr.items.count;
    }

    APP_LOGI(TAG, "text_done", "kind=%s ms=%u count=%u", voice_query_kind_name(kind),
             (unsigned)ms, (unsigned)s_qr.items.count);

    (void)publish(kind);
    if (out != NULL) {
        out->kind = kind; /* 文字路径不改写 kind：调用方要看到真实的「池满」失败
                             * 是不可能的（这里没有升级路径），保持可观测 */
    }
    return APP_OK;
}
