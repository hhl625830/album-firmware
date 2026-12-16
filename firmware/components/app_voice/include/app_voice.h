/**
 * app_voice.h — 语音入口（开发文档 §1.2）
 *
 * 链路：WakeNet9 唤醒 → 录音 → 上行 ASR → 检索 → 出图（PRD §8 #6：ASR 文本永不上屏）。
 * 唤醒前音频不出端；静音状态下麦克风硬关。文字输入与 PLAY 长按是等价降级入口，
 * 二者与语音共享同一个 ConversationTurn → SearchResult 内核。
 *
 * 本头文件是**所有语音时序阈值的唯一真相**（设计 §8.2）：voice_sm.c 只同值引用，
 * host 单测直接断言这些名字对应的行为，不许在别处再写一遍数字。
 * 纯头文件：只依赖 stdint/stdbool/app_err，host 可编译（voice_sm / voice_pcm / voice_rec
 * 三个模块连同它们的用例都建立在这个性质上）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 唤醒 → VAD 起音 的窗口。超时静默回 IDLE（误唤醒，无文案，FALSE_WAKE++）。
 * 改名自 CMD_WINDOW：这里等的是「开口」，不是整轮对话的时长。 */
#define APP_VOICE_ONSET_WINDOW_MS 5000U

/* 判停：连续这么久没有 VAD=speech 就认为说完了。
 * ⚠️ 判停的真相是**我们自己的计时器**（voice_sm 按帧 delta 累加），不是 AFE 的
 * vad_min_noise_ms —— 后者只回答「这一帧有没有人声」。两层阈值叠加会把 1.2s
 * 变成 2.2s，用户会觉得「说完了它还在等」。 */
#define APP_VOICE_SILENCE_END_MS 1200U

/* 单轮录音上限（PRD A12：10s 自动停）。到点按 REC_END 处理 —— 把手上的音频送出去，
 * 而不是丢弃：用户说了 10s 说明他有话要说。 */
#define APP_VOICE_REC_MAX_MS 10000U

/* 有效语音下限：累计 VAD=speech 不足这个时长就丢弃，不产生任何上行
 * （否则「喂」一声也会打一次 ASR，白花钱还多半返回空）。 */
#define APP_VOICE_MIN_SPEECH_MS 400U

/* 预录：起音判出来的时候，句首已经被 VAD 的 min_speech 窗口吃掉了，
 * 所以常驻一个 300ms 的环形尾巴，起音时补回录音缓冲头部。 */
#define APP_VOICE_PREROLL_MS 300U

/* 上行两级超时（设计 §2.10b）：socket 2500，整条请求（含 1 次重试）共享 6500。
 * 6500 < wdt 10s，是「voice 任务可以合法阻塞」的前提。T03 使用。 */
#define APP_VOICE_UPLINK_TIMEOUT_MS  2500U
#define APP_VOICE_UPLINK_DEADLINE_MS 6500U

/* 失败态驻留：ERR_ASR / ERR_NET / OFFLINE 3s，EMPTY 6s（留给老人读完一句话）。 */
#define APP_VOICE_ERR_HOLD_MS   3000U
#define APP_VOICE_EMPTY_HOLD_MS 6000U

/**
 * 「照片上屏」的等待上限。命中候选后进入 HOLD 等 `EV_PHOTO_READY`，
 * 等到了立刻回 IDLE（驻留期本来就把麦克风关着，多等一秒就是多一秒听不见）。
 *
 * 为什么必须**有界**：`vsm_enter_hold(..., 0)` 是"不自动结束"，而照片下载失败时
 * `EV_PHOTO_READY` 永远不会来 —— 那条路上麦克风会一直关着，用户喊什么都没反应，
 * 且没有任何文案解释。6s = 取图 P95（1.5s）的 4 倍，覆盖一次重试 + 慢卡。
 */
#define APP_VOICE_PHOTO_WAIT_MS 6000U

/**
 * carry 累加器容量（**每通道**样本数；carry 本体存的是 M/R 两路交织，字节容量 = 2×本值）。
 * 必须 ≥ 2 × 最大喂入帧长 + chunk - 1。
 *
 * 启用 AEC 后 AFE 输入格式 "MR"，`get_feed_chunksize()` 由 160 变为 512（AEC 帧长，
 * 见 afe_port.c 的反汇编结论），采集仍是 320 样本/20ms，lcm(320,512)=2560 →
 * 8 帧进 5 帧出；稳态每通道 carry_n ∈ [0, 511]，push 后最多 831。
 * 2048 是 2.4 倍余量，留的是「chunk 变大」与「某次不 consume 的容错」。
 */
#define APP_VOICE_CARRY_SAMPLES 2048U

/** 预录样本数 = 300ms × 16 样本/ms = 4800（16kHz 单声道） */
#define APP_VOICE_PREROLL_SAMPLES (APP_VOICE_PREROLL_MS * 16U)

/**
 * 单轮 PCM 上限（字节）= 10s × 16000 × 2B = 320000。
 *
 * 与 app_buf.h 的 320KiB 容量是两件事：容量是「缓冲有多大」，这里是「一轮最多写多少」。
 * 两者差 2768B，正好容纳 44B WAV 头 + 尾部对齐余量，所以净录音时长仍是整整 10.0s。
 */
#define APP_VOICE_REC_PCM_MAX_BYTES (APP_VOICE_REC_MAX_MS * 16U * 2U)

/**
 * 唤醒提示音（PRD P1-2 earcon）。唤醒被状态机接纳后由 voice 任务**非阻塞**提交，
 * 播放任务现算 2kHz 正弦 200ms；AEC 已接同源回采，播报期间麦克风保持开启。
 * 连续唤醒有 1s 去抖，防止播放声本身或重复喊词把提示音叠成一串。
 */
#define APP_VOICE_EARCON_HZ        2000U
#define APP_VOICE_EARCON_MS        200U
#define APP_VOICE_EARCON_DEBOUNCE_MS 1000U

app_err_t voice_start(void);
app_err_t voice_set_muted(bool muted);
bool      voice_is_muted(void);

/**
 * 语音域的**全部**可观测状态，一次性打全（控制台 `voice stat` 用）。
 *
 * 为什么需要这个而不是让控制台自己拼：静音这件事有**四个**载体 ——
 * `voice_is_muted()`（意图）、`audio_mic_enabled()`（硬件）、
 * `app_state.muted`（屏上角标/横条读的那份）、以及 AFE 是否在跑。
 * 只看其中一两个，就会出现"日志说开着麦，屏上还挂着已关闭"，而现场无法判断
 * 到底是哪一层没跟上。把四者放进同一行输出，是唯一能一眼看出「谁不一致」的办法。
 *
 * 字段全部是定长标量：本头文件必须保持「只依赖 stdint」的纯洁性（host 可编译）。
 */
typedef struct {
    bool     started;      /* 任务与 AFE 都起来了 */
    bool     muted;        /* voice_is_muted()：静音的意图真相 */
    bool     mic_enabled;  /* audio_mic_enabled()：硬件真实状态 */
    bool     state_muted;  /* app_state.muted：屏上读的那份 */
    bool     mic_fault;    /* app_state.mic_fault：常驻横条"请重启相框" */
    bool     auto_muted;   /* 「因未配对而自动静音」，配对成功后会自动解除 */
    bool     aec;          /* AFE 实例是否真的开了 AEC（"MR" 回采链路自检） */
    bool     buf_ok;       /* 320KiB 录音缓冲拿到了 */
    uint8_t  state;        /* vsm_state_t（0=IDLE 1=LISTENING 2=RECORDING 3=BUSY 4=HOLD） */
    uint32_t buf_cap;      /* 录音缓冲容量（字节） */
    uint32_t rec_bytes;    /* 本轮已录 PCM 字节（不含 44B 头） */
    uint32_t rec_ms;       /* 本轮已录时长 */
    uint32_t speech_ms;    /* 本轮累计 VAD=speech 时长 */
    uint32_t silent_ms;    /* 本轮连续静音时长（判停判据） */
} voice_status_t;

/** 读一次全量状态。未 start 时也返回 OK（字段为默认值），便于开机后立刻自检 */
app_err_t voice_status(voice_status_t *out);

/**
 * 文字入口：与语音走同一检索语义（PRD：文字输入是语音的等价降级入口）。
 *
 * 实现走 `net_search()`（`/v1/devices/dialog/query`）而不是给 `voice/query` 造一段
 * 假 WAV：后者要付一整次 ASR 的钱，而且识别出来的文本未必等于用户输入的那句。
 * 候选表与降级位由同一个 `app_search_parse()` 校验，所以 A11（同语句的语音与文字
 * 结果同序）在设备侧成立。
 *
 * ⚠️ 阻塞：最长一次 HTTP 往返（≤8s）。只允许控制台/触摸这类非实时上下文调用，
 * **不许**在语音任务或事件回调里调。
 */
app_err_t voice_submit_text(const char *text);

#ifdef __cplusplus
}
#endif
