/**
 * voice_sm.h — 语音状态机（纯逻辑，host 可测，零 FreeRTOS / esp 依赖）
 *
 * 为什么单独一个模块：PRD 里「喊一声 → 等 5s → 说一句 → 1.2s 静音判停 → 10s 上限」
 * 这四条时间线是**产品契约**，不是实现细节。把计时埋在任务体里，就只能上板用秒表测；
 * 放在这里，host 上一次跑完 24 条边界，快进 10 秒不需要真等 10 秒。
 *
 * 状态与允许的迁移（图也画在 docs/architecture/语音链路-类图.mermaid）：
 *
 *   IDLE ──wake──► LISTENING ──VAD speech──► RECORDING ──判停/上限──► (BUSY | IDLE)
 *     ▲                │                          │
 *     │                └──5s 无起音──┐            └──取消 / 有效语音不足──┐
 *     │                              ▼                                    ▼
 *     └──────────────────────────── IDLE ──► HOLD ──驻留结束──► IDLE
 *
 * 关键约定（调用方必须遵守，否则「没反应」这类故障无法归因）：
 *   1. **一帧只喂一次**：`vsm_on_frame()` 每 AFE 帧（32ms）调一次，`now_ms` 必须是单调毫秒。
 *      计时靠相邻两次调用的差值累加，所以「喂慢了」会体现为 speech 时长偏大 —— 这正是
 *      我们想要的归因方向（宁可多录，也不要静默截断用户的句子）。
 *   2. **帧与 tick 分工**：有音频走 `vsm_on_frame()`；没音频（BUSY 上行期 / HOLD 驻留期）
 *      走 `vsm_on_tick()`。HOLD 的到期只在 tick 里判 —— 那时麦克风是关的，根本不会有帧。
 *   3. **误唤醒的判定交给调用方**：起音窗口超时与「有效语音不足」都返回 `VSM_OUT_REC_ABORT`
 *      （两者对屏上的表现完全一样：回那张照片，无文案）。要不要 `FALSE_WAKE++`，由调用方
 *      看**调用前**的状态决定：调用前是 LISTENING 就是误唤醒，是 RECORDING 就是用户没说完。
 *      状态机不替它记这笔账，因为遥测口径属于产品，不属于算法。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h> /* NULL */
#include <stdint.h>

#include "app_voice.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VSM_IDLE = 0,  /* 常驻监听：喂 WakeNet，不录音 */
    VSM_LISTENING, /* 已唤醒，等起音：preroll 环形缓冲持续写入，WakeNet 已关 */
    VSM_RECORDING, /* 起音后：AFE 输出写进录音缓冲，累计 speech/silence */
    VSM_BUSY,      /* 上行/检索中：不喂音频、不看 VAD（麦已硬关） */
    VSM_HOLD,      /* 失败态驻留：屏上是「没听清」/「没有联网」，到期自动回 IDLE */
} vsm_state_t;

typedef enum {
    VSM_OUT_NONE = 0,    VSM_OUT_WAKE,     /* 唤醒被接受 → 发 EV_VOICE_WAKE，关 wakenet，清 preroll */
    VSM_OUT_ONSET,    /* VAD 起音 → 发 EV_VOICE_RECORDING，把 preroll 写进录音缓冲 */
    VSM_OUT_REC_END,  /* 录音正常结束（判停或 10s 上限）→ 打包上行 */
    VSM_OUT_REC_ABORT,/* 取消 / 起音超时 / 有效语音不足 → 丢弃缓冲，回 IDLE */
    VSM_OUT_HOLD_END, /* 失败态驻留结束 → 发 EV_VOICE_IDLE */
} vsm_out_t;

/**
 * 单帧时间增量的截断上限。
 *
 * 正常帧间隔 32ms（AFE 512 样本 @16k），偶尔 40ms。若两次调用间隔远大于此，说明
 * voice 任务被卡住了（uplink 阻塞 / flash 擦除 / 日志塞满串口）。照实累加会让
 * 「静音 1.2s」被一次卡顿冲过线，把用户说了一半的句子截断 —— 那是最难解释的失败。
 * 放在头文件里而不是 .c 里，是因为 host 用例要断言这条截断确实生效（改值必须被测试看见）。
 */
#define VSM_FRAME_DT_CLAMP_MS 200U

typedef struct {
    vsm_state_t st;    uint32_t    t_state;    /* 进入当前状态的时刻（ms，单调） */
    uint32_t    t_onset;    /* 本轮起音时刻（算 e2e 用；0 = 本轮还没起音） */
    uint32_t    t_last;     /* 上一次喂帧的时刻（算帧间隔 delta） */
    uint32_t    speech_ms;  /* 本轮累计 VAD=speech 时长 */
    uint32_t    silence_ms; /* 本轮连续 VAD=silence 时长 */
    uint32_t    hold_ms;    /* HOLD 驻留上限（3s / 6s；0 = 不自动结束） */
} vsm_t;

/** 初始化到 IDLE。`now_ms` 由调用方给（host 测试用假时钟，设备用 app_core_uptime_ms） */
void vsm_init(vsm_t *s, uint32_t now_ms);

/**
 * 唤醒命中。只有 IDLE 能接受；其余状态（录音中 / 上行中 / 驻留中）置 `*ignored = true`
 * 并返回 NONE —— 顺便让调用方记一次 `WAKE_IGNORED_BUSY`（P0-11 遥测项）。
 * `ignored` 可为 NULL。
 */
vsm_out_t vsm_on_wake(vsm_t *s, uint32_t now_ms, bool *ignored);

/** 每 AFE 帧一次（32ms）。IDLE / BUSY / HOLD 下返回 NONE（这些状态的计时不走这里） */
vsm_out_t vsm_on_frame(vsm_t *s, uint32_t now_ms, bool vad_speech);

/** 无帧推进（BUSY 上行期、HOLD 驻留期）。只可能返回 NONE 或 HOLD_END */
vsm_out_t vsm_on_tick(vsm_t *s, uint32_t now_ms);

/** 触摸取消 / 静音强制打断：LISTENING、RECORDING 下生效，回 IDLE */
vsm_out_t vsm_on_cancel(vsm_t *s, uint32_t now_ms);

/** 是否应该喂 WakeNet（== IDLE）。AFE 的 enable/disable_wakenet 只由它驱动 */
bool vsm_should_feed_wakenet(const vsm_t *s);

/** 麦克风是否该开着（IDLE / LISTENING / RECORDING）。BUSY 与 HOLD 一律关麦 */
bool vsm_mic_wanted(const vsm_t *s);

/** 录音结束、上行开始 */
void vsm_enter_busy(vsm_t *s, uint32_t now_ms);

/** 进失败态驻留。`hold_ms` = 驻留时长上限（APP_VOICE_ERR_HOLD_MS / EMPTY_HOLD_MS） */
void vsm_enter_hold(vsm_t *s, uint32_t now_ms, uint32_t hold_ms);

/** 当前状态（只读便利函数，避免调用方到处写 s->st） */
vsm_state_t vsm_state(const vsm_t *s);

#ifdef __cplusplus
}
#endif
