/**
 * voice_query.h — 语音上行响应 → 用户可见结论（**纯逻辑**，host 可测）
 *
 * 为什么解析要独立于传输：`net_voice_query()` 需要 socket、需要真机；而「400 该说
 * 什么、`asr.status=empty` 该说什么」是**产品契约**（PRD §6 的 #6/#7 两条文案 +
 * 设计 §2.10b 的 12 行映射表）。把它埋在需要 socket 的函数里，就等于把一张可以
 * 穷举的表变成只能上板试的猜测 —— 而且没人会在改文案时去跑真机。
 *
 * 分工（与 app_search 完全同构）：
 *
 *   net_voice_query()      只做传输：发 WAV、收回字节、给出 HTTP 状态码
 *   voice_query_parse()    只做语义：字节 → VQR_* + 候选表（本文件）
 *   voice_uplink.c         只做副作用：发事件、进驻留态（需要 FreeRTOS）
 *
 * 一个关键的一致性约束：**网络来的候选表与总线上的候选表走同一个校验器**。
 * 本模块不自己判 uuid 合法性、不自己去重，而是把 items 拼成 app_search.h 定义的
 * 定长载荷，再调 `app_search_parse()`。否则「云端返回错数据」与「别人往事件队列里
 * 塞了错数据」会有两套判据，而两套判据迟早给出不同答案。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "app_search.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 识别文本上限（含 NUL）。只进日志与控制台，>64 汉字截断（PRD P0-10：文本永不上屏） */
#define APP_VOICE_TRANSCRIPT_MAX 96

/** 幂等键上限：`"vq-" + 36 位 uuid` + NUL */
#define APP_VOICE_IDEM_MAX 40

/**
 * 一次上行的结论。取值即「屏上该说什么」，不是「传输发生了什么」。
 *
 * ⚠️ 与设计文档 §4.5 的枚举相比，本实现**末尾追加了 `VQR_NET_FAIL`**：
 * 那张 12 行映射表里有 4 行（401/403、409、429、传输失败）都落到
 * `VQR_NET_FAIL`，但类图里漏了这个值。前五个值保持设计文档的原值不变
 * （追加而不是插入，与事件枚举同一条纪律）。
 *
 * 为什么不复用 `VQR_BAD_RESP` 承担「网络不太好」：两者的**日志级别不同** ——
 * BAD_RESP 是我们的契约漂移（必须 ERROR），NET_FAIL 是环境问题（WARN）。
 * 合并之后「后端改字段」会被当成「用户网不好」，永远没人去修。
 */
typedef enum {
    VQR_MATCHED = 0,   /* 正常出图 */
    VQR_DEGRADED,      /* 出图 + 右上角标（引擎降级但仍有候选） */
    VQR_NOT_FOUND,     /* 没有找到 / 换个说法（6s 驻留） */
    VQR_ASR_EMPTY,     /* 没听清 / 请再说一次（3s 驻留） */
    VQR_BAD_RESP,      /* 报文非法（我方或后端契约漂移，调用方必须打 ERROR） */
    VQR_NET_FAIL       /* 网络不太好（传输失败 / 401 / 409 / 429 / 其它 4xx-5xx） */
} voice_qr_kind_t;

typedef struct {
    voice_qr_kind_t     kind;
    /** 候选表（flags 已含 APP_SEARCH_FLAG_DEGRADED 位）。kind 非 MATCHED/DEGRADED 时 count=0 */
    app_search_result_t items;
    /** 遥测三项（设计 §2.10b 的 latency_ms 与 asr.ms）。缺失一律 0，不是错误 */
    uint32_t            asr_ms;
    uint32_t            search_ms;
    uint32_t            total_ms;
    /** 识别文本。只进日志/控制台；PRD §8 #6 明确**永不上屏** */
    char                transcript[APP_VOICE_TRANSCRIPT_MAX];
} voice_query_result_t;

/**
 * 解析 200 响应正文。
 *
 * 返回 APP_OK 时 `out->kind` 一定不是 VQR_BAD_RESP。
 * 返回 APP_ERR_PARSE 时 `out` 已被清零（kind = VQR_MATCHED 是零值 —— 所以
 * **调用方必须先看返回值再看 kind**；这条有点反直觉，但它比"返回错误却留着一个
 * 半解析的 kind"安全：后者会让上层把一次解析失败当成一次成功出图）。
 *
 * 判据（逐条对应设计 §2.10b 的 200 三行）：
 *   - `asr.status` 缺失 / 不是三个已知值        → APP_ERR_PARSE
 *   - `asr.status == "empty"`                  → VQR_ASR_EMPTY（**不看 result**：
 *     后端在空识别时给的是 `not_found` + 空 items，照 result 判会变成"没有找到"，
 *     而实际原因是"没听清" —— 这是两句话，用户该做的动作也不同）
 *   - `asr.status == "low_confidence"`         → 与 ok 同路（有文本就继续查结果）
 *   - `result.status` 缺失 / 不是三个已知值      → APP_ERR_PARSE
 *   - `matched` 但 items 为空                   → VQR_NOT_FOUND
 *   - `degraded` 但 items 为空                  → VQR_NOT_FOUND（降级但无候选，
 *     屏上只能出"没有找到"；后端也这么给）
 *   - `not_found`                               → VQR_NOT_FOUND
 */
app_err_t voice_query_parse(const char *json, size_t len, voice_query_result_t *out);

/**
 * HTTP 状态码 → 结论。**只用于非 2xx**（2xx 的正文分类走 voice_query_parse）。
 *
 * 12 行映射表里属于"状态码就能定"的 8 行集中在这里，host 可以逐行穷举：
 *
 *   400 INVALID_ARGUMENT  → VQR_BAD_RESP   （我方 bug：非 WAV / 采样率 / X-Audio-Ms 越界）
 *   413 AUDIO_TOO_LARGE   → VQR_BAD_RESP   （我方 bug：算错了上限）
 *   401 / 403             → VQR_NET_FAIL   （P0 不做专属页；令牌问题由 401 兜底换新）
 *   409 IDEMPOTENT_IN_FLIGHT → VQR_NET_FAIL（上一次同 key 还在跑，**不立刻重试**）
 *   429 RATE_LIMITED      → VQR_NET_FAIL   （户级熔断，重试只会更糟）
 *   502 ASR_UPSTREAM      → VQR_ASR_EMPTY  （用户能做的事与"没听清"完全相同）
 *   504 ASR_TIMEOUT       → VQR_ASR_EMPTY
 *   其余                  → VQR_NET_FAIL   （未知状态码按环境问题处理，不按我方 bug）
 *
 * 2xx 也返回 VQR_NET_FAIL 而不是 VQR_MATCHED：本函数不知道正文，返回 MATCHED 会让
 * 「忘了看 status 就调我」的调用方直接宣布出图成功。宁可给一个明显的失败信号。
 */
voice_qr_kind_t voice_query_classify_status(int http_status);

/** 枚举名（日志/控制台用，避免到处写 switch 拼字符串） */
const char *voice_query_kind_name(voice_qr_kind_t kind);

#ifdef __cplusplus
}
#endif
