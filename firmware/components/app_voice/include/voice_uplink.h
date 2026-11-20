/**
 * voice_uplink.h — 一次上行的胶水层（传输 → 分类 → 发事件）
 *
 * 这一层只做三件必须在线程上下文里做的事：
 *   1. 生成幂等键（**每轮一个**，两次尝试复用同一个）；
 *   2. 调 `net_voice_query()` 并调 `voice_query_parse()` / `voice_query_classify_status()`
 *      得到结论；
 *   3. 把结论变成**事件**（`app_search_publish_*` / `EV_VOICE_ERR_*`）与遥测计数。
 *
 * 它**不碰状态机**：`vsm_enter_busy()` / `vsm_enter_hold()` 由 app_voice.c 在调用前后做。
 * 理由：状态机的 `now_ms` 是「喂帧时刻」，而本层可能阻塞 6.5s —— 让它自己算时刻会
 * 让「驻留 3s 从哪一刻开始算」在两层各有一份答案。**时刻只有一个来源（调用方）。**
 *
 * 本层也不决定屏上文案：文案归 ui_model。这里只选事件 ID。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "voice_query.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一次上行的结果摘要（给调用方决定驻留时长与日志用） */
typedef struct {
    voice_qr_kind_t kind;      /* 结论；见 voice_query.h */
    uint32_t        uplink_ms; /* 本层耗时（含两次尝试、含重试） */
    uint32_t        asr_ms;    /* 服务端报的 ASR 毫秒（0 = 没报） */
    uint32_t        search_ms; /* 服务端报的检索毫秒 */
    uint32_t        total_ms;  /* 服务端报的端到端毫秒 */
    uint8_t         count;     /* 候选张数（仅 MATCHED / DEGRADED） */
} voice_uplink_report_t;

/**
 * 把一段打好包的 WAV 送上去，按结论发事件。
 *
 * `wav` / `wav_len` 来自 `voice_rec_finish()`（44B 头 + PCM，就地躺在 PSRAM 里，
 * **不再拷第二份**）。函数返回后缓冲可被覆写。
 *
 * `audio_ms` 进 `X-Audio-Ms`：传 **WAV 时长**而不是"有效语音时长"（见 app_net.h）。
 *
 * 返回值：
 *   - `APP_OK`：得到了一个结论（**包括 VQR_NET_FAIL** —— "网络不好"也是一个结论）
 *   - `APP_ERR_INVALID_ARG`：参数不合法（空 WAV 等），此时没有发任何事件
 *
 * 事件副作用（这是本层唯一对外可见的行为，逐条列清）：
 *   - MATCHED / DEGRADED → `app_search_publish_result()`（句柄池满时**退化为
 *     `app_search_publish_not_found()`**，并把 kind 改成 NOT_FOUND —— 见 .c 里的理由）
 *   - NOT_FOUND          → `app_search_publish_not_found()`
 *   - ASR_EMPTY          → `EV_VOICE_ERR_ASR`（"没听清"，不是"网络不太好"）
 *   - BAD_RESP / NET_FAIL→ `EV_VOICE_ERR_NET`
 *
 * ⚠️ 本函数会**阻塞最长 6.5s**（`APP_NET_VOICE_DEADLINE_MS`）。只允许在 voice 任务里调
 * （它头上挂着 10s 的 wdt，6.5s 是设计给它的预算）。
 */
app_err_t voice_uplink_send(const uint8_t *wav, size_t wav_len, uint32_t audio_ms,
                            voice_uplink_report_t *out);

/**
 * 文字入口（控制台 `voice say` / 触摸降级入口）：走**同一条检索内核**，但没有音频。
 *
 * 为什么不是"造一段假 WAV 骗过后端"：那条路的成本是一整个 ASR（钱 + 600ms），
 * 而且识别出来的文本未必等于用户输入的那句 —— 调试入口不该伪造结果。
 * 它走 `net_search()`（`/v1/devices/dialog/query`），与语音共用 ConversationTurn →
 * SearchResult 内核，这正是 PRD 说的「文字输入与语音是等价降级入口」。
 *
 * 事件副作用与 voice_uplink_send 的形状一致（START 由调用方先发）。
 */
app_err_t voice_uplink_submit_text(const char *text, voice_uplink_report_t *out);

#ifdef __cplusplus
}
#endif
