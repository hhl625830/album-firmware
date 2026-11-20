/**
 * voice_query.c — 上行响应解析与状态码分类（纯逻辑）
 *
 * 与 app_json.c / app_search.c 同一类：吃不可信网络字节，只允许 libc + app_core 的
 * 两个纯解析器（app_json / app_search）。**不链 FreeRTOS、不链 esp 头** ——
 * `test/host/t_voice_query.c` 直接把它编进 host 二进制，逐行断言 12 行映射表。
 */
#include "voice_query.h"

#include <stdio.h>
#include <string.h>

#include "app_json.h"

/** uint64 → uint32 饱和转换：毫秒数超 32 位只可能是脏数据，钳到上限而不是回绕 */
static uint32_t clamp_u32(uint64_t v)
{
    return (v > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)v;
}

static bool str_is(const char *s, const char *lit)
{
    return strcmp(s, lit) == 0;
}

app_err_t voice_query_parse(const char *json, size_t len, voice_query_result_t *out)
{
    if (json == NULL || out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    /* 先清零：失败路径上 out 里不许留着上一次的候选表（调用方可能复用一个栈变量） */
    memset(out, 0, sizeof(*out));

    /* ---------------- asr 段 ---------------- */
    char asr_status[24];
    if (app_json_get_str(json, len, "asr.status", asr_status, sizeof(asr_status), NULL) != APP_OK) {
        return APP_ERR_PARSE;
    }

    /* 遥测三项：缺失不是错误（老后端 / 降级实现可能不带），缺了就是 0 */
    uint64_t v = 0U;
    if (app_json_get_u64(json, len, "asr.ms", &v) == APP_OK) {
        out->asr_ms = clamp_u32(v);
    }
    if (app_json_get_u64(json, len, "latency_ms.search", &v) == APP_OK) {
        out->search_ms = clamp_u32(v);
    }
    if (app_json_get_u64(json, len, "latency_ms.total", &v) == APP_OK) {
        out->total_ms = clamp_u32(v);
    }
    /* 文本只进日志：读不到/太长都不影响结论。太长时 app_json 返回 NO_MEM 且 out 已被
     * 截断写满，正是我们想要的「截断」语义 */
    (void)app_json_get_str(json, len, "transcript", out->transcript, sizeof(out->transcript), NULL);

    const bool asr_ok    = str_is(asr_status, "ok");
    const bool asr_low   = str_is(asr_status, "low_confidence");
    const bool asr_empty = str_is(asr_status, "empty");
    if (!asr_ok && !asr_low && !asr_empty) {
        return APP_ERR_PARSE;
    }

    if (asr_empty) {
        /* **不看 result**：后端在空识别时给的是 not_found + 空 items。
         * 照 result 判会落到「没有找到 / 换个说法」，而真实原因是「没听清」——
         * 用户该做的动作不同（前者要换词，后者只要再说一遍）。 */
        out->kind = VQR_ASR_EMPTY;
        return APP_OK;
    }

    /* ---------------- result 段 ---------------- */
    char res_status[24];
    if (app_json_get_str(json, len, "result.status", res_status, sizeof(res_status), NULL) != APP_OK) {
        return APP_ERR_PARSE;
    }

    if (str_is(res_status, "not_found")) {
        out->kind = VQR_NOT_FOUND;
        return APP_OK;
    }

    const bool matched  = str_is(res_status, "matched");
    const bool degraded = str_is(res_status, "degraded");
    if (!matched && !degraded) {
        return APP_ERR_PARSE;
    }

    size_t n_items = 0U;
    if (app_json_array_len(json, len, "result.items", &n_items) != APP_OK) {
        return APP_ERR_PARSE;
    }
    if (n_items == 0U) {
        /* matched / degraded 都可能给空列表（后端在「降级但无候选」时就是这么给的）。
         * 空列表对用户来说只有一种结论：没有找到 */
        out->kind = VQR_NOT_FOUND;
        return APP_OK;
    }
    if (n_items > (size_t)APP_SEARCH_MAX) {
        n_items = (size_t)APP_SEARCH_MAX; /* 产品上限 9：多出来的不是错误，只是本机一页放不下 */
    }

    /* 拼成 app_search.h 的定长载荷，交给**同一个**校验器解 —— 见头文件里的理由 */
    uint8_t payload[APP_SEARCH_FLAGS_OFF(APP_SEARCH_MAX) + 1U];
    payload[0] = (uint8_t)n_items;

    for (size_t i = 0; i < n_items; i++) {
        char path[48];
        const int pn = snprintf(path, sizeof(path), "result.items[%u].asset_id", (unsigned)i);
        if (pn <= 0 || (size_t)pn >= sizeof(path)) {
            return APP_ERR_PARSE;
        }

        char id[APP_SEARCH_ID_MAX];
        if (app_json_get_str(json, len, path, id, sizeof(id), NULL) != APP_OK) {
            return APP_ERR_PARSE;
        }
        /* 定长 36 是本项目 uuid 的唯一形态；长度不对说明契约变了。
         * 注意：id 超过 36 时 app_json_get_str 返回 APP_ERR_NO_MEM（截断），
         * 上面那一行已经挡住了，这里再算一次是为了「正好 36」这一条也显式成立 */
        if (strlen(id) != (size_t)APP_SEARCH_ID_LEN) {
            return APP_ERR_PARSE;
        }
        memcpy(payload + 1U + i * (size_t)APP_SEARCH_ID_LEN, id, (size_t)APP_SEARCH_ID_LEN);
    }

    payload[APP_SEARCH_FLAGS_OFF(n_items)] =
        degraded ? (uint8_t)APP_SEARCH_FLAG_DEGRADED : (uint8_t)0U;

    const app_err_t perr =
        app_search_parse(payload, APP_SEARCH_FLAGS_OFF(n_items) + 1U, &out->items);
    if (perr != APP_OK) {
        /* 校验器的 INVALID_ARG 在这里的语义是「云端给了非法的 uuid / 重复 id」，
         * 对上层统一是「报文非法」。NO_MEM 原样上抛（那是本机内存问题） */
        return (perr == APP_ERR_INVALID_ARG) ? APP_ERR_PARSE : perr;
    }

    out->kind = degraded ? VQR_DEGRADED : VQR_MATCHED;
    return APP_OK;
}

voice_qr_kind_t voice_query_classify_status(int http_status)
{
    switch (http_status) {
    case 400: /* INVALID_ARGUMENT：非 WAV / 采样率错 / X-Audio-Ms 越界 —— 都是我方 bug */
    case 413: /* AUDIO_TOO_LARGE：同上 */
        return VQR_BAD_RESP;

    case 401: /* UNAUTHENTICATED：凭据被解绑/失效 —— P0 不做专属页，按网络问题说 */
    case 403: /* FORBIDDEN */
    case 409: /* IDEMPOTENT_IN_FLIGHT：上一次同 key 还在跑，**不立刻重试**（避免三连） */
    case 429: /* RATE_LIMITED：户级频率/预算熔断 */
        return VQR_NET_FAIL;

    case 502: /* ASR_UPSTREAM：供应商 5xx / 熔断打开 */
    case 504: /* ASR_TIMEOUT：ASR 超 3s */
        /* 用户能做的事与"没听清"完全相同（再说一遍）。文案合并，**日志分开** ——
         * 这两条是服务端故障，必须能被遥测区分出来 */
        return VQR_ASR_EMPTY;

    default:
        /* 其余 4xx/5xx 与 0/-1：按环境问题处理。**不按 VQR_BAD_RESP** ——
         * 未知状态码更可能是网关/CDN 插进来的，不是我们的契约漂移 */
        return VQR_NET_FAIL;
    }
}

const char *voice_query_kind_name(voice_qr_kind_t kind)
{
    switch (kind) {
    case VQR_MATCHED:    return "matched";
    case VQR_DEGRADED:   return "degraded";
    case VQR_NOT_FOUND:  return "not_found";
    case VQR_ASR_EMPTY:  return "asr_empty";
    case VQR_BAD_RESP:   return "bad_resp";
    case VQR_NET_FAIL:   return "net_fail";
    default:             return "unknown";
    }
}
