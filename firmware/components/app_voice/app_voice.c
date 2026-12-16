/**
 * app_voice.c — 语音域任务体：常驻监听 → 唤醒 → 等起音 → 录音 → （T03 接上行）
 *
 * 本文件是**唯一**允许调 `audio_mic_enable()` 的地方（静音唯一写者），也是唯一
 * 允许调 `afe_*` 的地方。三件事在这里汇合：采集环（app_audio）、AFE（esp-sr）、
 * 状态机与录音缓冲（voice_sm / voice_rec / voice_pcm，全是可 host 测的纯逻辑）。
 *
 * 音频链路（2026-12-16 回退）：AFE 用单声道 "M"，本文件只读主麦帧
 * （`audio_read_frame_mono()`）喂 AFE。曾短暂接入 "MR" + AEC 全双工，真机 coredump
 * 证明该模式下 WakeNet 推理必 panic，且旧固件靠 deadline 永久暂停 wakenet 掩盖它
 * （代价是语音完全唤不醒）；因 TTS 播报未接、AEC 无收益，回退到 12-10 验证过的
 * 单声道链路。app_audio 的 DAC 播放/AEC 回采保留但不再被本文件消费。
 * 静音与状态机（BUSY/HOLD）决定 `want_mic`。
 *
 * 本批（T03）边界：**从唤醒一路到「屏上出现那张照片」已经打通** ——
 *   REC_END → 关麦 → EV_SEARCH_START → BUSY → voice_uplink_send()（同步阻塞 ≤6.5s）
 *   → 按结论进 HOLD（有候选等 EV_PHOTO_READY，没找到 6s，没听清/失败 3s）。
 * 出图本身仍归 app_photo（它订阅 EV_SEARCH_RESULT，取图后发 EV_PHOTO_READY），
 * 本文件不碰图片字节。
 *
 * 四条实时域纪律（违反任何一条都会以「偶发」的形式出现，最难查）：
 *
 *   1. 事件回调（prio15 的 evt 任务，期限 5ms）里**只**置标志 + app_task_notify()。
 *      绝不调 audio_mic_enable()（内含 vTaskDelay(40ms)）、绝不碰 afe_*、绝不 HTTP。
 *   2. 只有 IDLE 才喂唤醒词：离开 IDLE 立刻 disable_wakenet，回 IDLE 才 enable。
 *      录音期继续跑 WakeNet 会在用户说话时反复命中同一个词。
 *   3. 本目录**不做任何堆操作**（check_fw_rt.sh 第 2 条）。录音缓冲来自
 *      app_buf_voice_rec()（开机取一次），carry / preroll / 采集帧全是静态数组。
 *   4. 不用 portMAX_DELAY（门禁第 3 条）：所有等待都是有界毫秒。
 */
#include "app_voice.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_task_wdt.h"
#include "esp_heap_caps.h"
#include "nvs.h"

#include "app_audio.h"
#include "app_core.h"
#include "app_net.h"

#include "afe_port.h"
#include "voice_feed.h"
#include "voice_pcm.h"
#include "voice_query.h"
#include "voice_rec.h"
#include "voice_sm.h"
#include "voice_uplink.h"

static const char *TAG = "app_voice";

/**
 * 上行的两级超时在两个组件里各有一份（app_net 不许依赖 app_voice，见分层表）。
 * 两处一旦不同值，"任务可以合法阻塞多久"就有两个答案 —— 钉在这里，改一处必炸。
 */
_Static_assert(APP_VOICE_UPLINK_DEADLINE_MS == APP_NET_VOICE_DEADLINE_MS,
               "voice 总预算与 net 的上行预算必须同值");
_Static_assert(APP_VOICE_UPLINK_TIMEOUT_MS <= APP_NET_VOICE_DEADLINE_MS,
               "单次 socket 超时不能大于整轮预算");

/** NVS：静音偏好（跨重启保持）。命名空间与 app_net 的凭据分开，互不牵连 */
#define VOICE_NVS_NAMESPACE "voice"
#define VOICE_NVS_KEY_MUTED "muted"

static bool s_started;
/** 静音真相。写者唯一 = 本文件（voice_set_muted） */
static bool s_muted = true;
/** 「因为在配对，所以默认静音」——配对成功后自动解除，不影响用户手动设置的静音 */
static bool s_auto_muted;

/* 录音缓冲（开机从 app_buf 取一次，之后只借指针；整个进程生命周期不迁移） */
static uint8_t *s_rec_buf;
static size_t   s_rec_cap;

static vsm_t         s_sm;
static voice_rec_t   s_rec;
static voice_carry_t s_carry;
/** feed 失败决策器（feed 返回值注入的纯逻辑，见 voice_feed.h 的真机 bug 说明） */
static voice_feed_gate_t s_feed_gate;

/* 热路径缓冲：内部 RAM（PSRAM 的 cache 抖动经不起 20ms 节拍放大）。
 * 单声道主麦 + 同一时隙的 AEC 参考各一块；2 路交织在 feed 前一拍现拼
 * （voice_aec_interleave，纯逻辑、host 可测），降混策略只有 app_audio 一份实现。 */
static int16_t s_mono[APP_AUDIO_MONO_SAMPLES];

/* 预录尾巴：线性、最老在 [0]、最新在 [n-1]。起音时整段塞进录音缓冲头部 */
static int16_t s_preroll[APP_VOICE_PREROLL_SAMPLES];
static size_t  s_preroll_n;

/** 上次 earcon 提交时刻（voice 任务单写，无需加锁）；0 = 本轮尚未播过 */
static uint32_t s_last_earcon_ms;

/* 事件标志：回调只写这里，工作全在 voice 任务里做 */
static volatile bool     s_flag_mute_toggle;
static volatile bool     s_flag_pair_bound;
static volatile bool     s_flag_photo_ready;
static volatile bool     s_flag_ota;
static volatile uint32_t s_ota_percent;

/* ------------------------------------------------------------------------- */
/* 小工具                                                                     */
/* ------------------------------------------------------------------------- */

static void post_ev(app_event_id_t id)
{
    app_event_t ev = { .id = id, .len = 0 };
    (void)app_event_post(&ev);
}

/**
 * 唤醒提示音：只提交，不等待（audio_play_tone 会阻塞 200ms+，voice 任务不能等）。
 * BUSY 是正常竞态（上一次 earcon 还在播 / 麦克风自检占用），提示音可丢，不记告警；
 * 其它错误才需要留日志，否则刷屏会把真正的唤醒统计淹掉。
 */
static void play_wake_earcon(uint32_t now_ms)
{
    if (!audio_dac_ready()) {
        return;
    }
    if (s_last_earcon_ms != 0U &&
        (uint32_t)(now_ms - s_last_earcon_ms) < APP_VOICE_EARCON_DEBOUNCE_MS) {
        return;
    }
    const app_err_t err = audio_play_tone_async(APP_VOICE_EARCON_HZ, APP_VOICE_EARCON_MS);
    if (err == APP_OK) {
        s_last_earcon_ms = now_ms;
    } else if (err != APP_ERR_BUSY && err != APP_ERR_NOT_SUPPORTED) {
        APP_LOGW(TAG, "earcon_fail", "err=%d", (int)err);
    }
}

static void preroll_reset(void)
{
    s_preroll_n = 0U;
}

/** 追加一帧到预录尾巴，始终保持「最多 300ms、最老→最新、线性」 */
static void preroll_push(const int16_t *mono, size_t n)
{
    if (mono == NULL || n == 0U) {
        return;
    }
    if (n >= (size_t)APP_VOICE_PREROLL_SAMPLES) {
        memcpy(s_preroll, mono + (n - (size_t)APP_VOICE_PREROLL_SAMPLES),
               (size_t)APP_VOICE_PREROLL_SAMPLES * sizeof(int16_t));
        s_preroll_n = (size_t)APP_VOICE_PREROLL_SAMPLES;
        return;
    }
    if (s_preroll_n + n > (size_t)APP_VOICE_PREROLL_SAMPLES) {
        const size_t drop = s_preroll_n + n - (size_t)APP_VOICE_PREROLL_SAMPLES;
        memmove(s_preroll, s_preroll + drop, (s_preroll_n - drop) * sizeof(int16_t));
        s_preroll_n -= drop;
    }
    memcpy(s_preroll + s_preroll_n, mono, n * sizeof(int16_t));
    s_preroll_n += n;
}

static bool load_muted_pref(bool *found)
{
    if (found != NULL) {
        *found = false;
    }
    nvs_handle_t h;
    if (nvs_open(VOICE_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return true; /* 没有命名空间 = 没有记录；默认静音 */
    }
    uint8_t v = 0U;
    const esp_err_t err = nvs_get_u8(h, VOICE_NVS_KEY_MUTED, &v);
    nvs_close(h);
    if (err != ESP_OK) {
        return true;
    }
    if (found != NULL) {
        *found = true;
    }
    return (v != 0U);
}

static void save_muted_pref(bool muted)
{
    nvs_handle_t h;
    if (nvs_open(VOICE_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        /* 存不下不影响本次运行：静音状态在内存里已经生效，最坏是重启后回到默认 */
        APP_LOGW(TAG, "nvs_open_fail", "stage=muted_pref");
        return;
    }
    (void)nvs_set_u8(h, VOICE_NVS_KEY_MUTED, muted ? 1U : 0U);
    (void)nvs_commit(h);
    nvs_close(h);
}

/* ------------------------------------------------------------------------- */
/* 状态迁移的执行侧                                                           */
/* ------------------------------------------------------------------------- */

static void restore_idle(uint32_t now_ms)
{
    vsm_init(&s_sm, now_ms);
    voice_carry_reset(&s_carry);
    s_last_earcon_ms = 0U;
    preroll_reset();
    /* 重新开唤醒前 afe_port_wakenet(true) 会 reset_buffer：上一轮的残留音频不能
     * 拿去算下一次唤醒（见 afe_port.h）。麦克风的真实开关由主循环的「对齐」一步做 */
    afe_port_wakenet(true);
}

/**
 * 把状态机的输出落到实际动作上。
 *
 * 这里是**状态迁移期间**唯一发事件的地方。上行链路的结果事件
 * （EV_SEARCH_RESULT / NOT_FOUND / ERR_ASR / ERR_NET）由 voice_uplink 自己发 ——
 * 它手上就拿着解析结果，再传回来发一次只会多一次 335B 的拷贝，还会让
 * 「谁发过什么事件」变成两张表。
 */
static void apply_out(vsm_out_t out, uint32_t now_ms)
{
    switch (out) {
        case VSM_OUT_NONE:
            break;

        case VSM_OUT_WAKE:
            afe_port_wakenet(false);
            preroll_reset();
            post_ev(EV_VOICE_WAKE);
            if (!net_is_online()) {
                /* PRD A5：断网要第一时间说，而且**不录音不上传** ——
                 * 让用户对着一台没网的设备说完一整句再失败，是双重浪费 */
                APP_LOGW(TAG, "wake_offline", "");
                post_ev(EV_VOICE_OFFLINE);
                vsm_enter_hold(&s_sm, now_ms, APP_VOICE_ERR_HOLD_MS);
            } else {
                post_ev(EV_VOICE_LISTENING);
            }
            break;

        case VSM_OUT_ONSET:
            post_ev(EV_VOICE_RECORDING);
            app_buf_voice_rec_reset();
            if (voice_rec_begin(&s_rec, s_rec_buf, s_rec_cap) == APP_OK) {
                /* 句首那 300ms 由预录尾巴补回：VAD 的 min_speech 窗口已经吃掉了它 */
                (void)voice_rec_seed_preroll(&s_rec, s_preroll, s_preroll_n);
            } else {
                APP_LOGE(TAG, "rec_begin_fail", "cap=%u", (unsigned)s_rec_cap);
            }
            break;

        case VSM_OUT_REC_END: {
            const size_t total = voice_rec_finish(&s_rec);
            if (total == 0U) {
                /* 状态机的 MIN_SPEECH 门槛（400ms）本该挡住这条路，
                 * 所以走到这里说明「状态机记的时长」与「缓冲里真有的字节」不一致 ——
                 * 内部缺陷。屏上不留文案（用户没做错任何事），但必须留日志 */
                APP_LOGE(TAG, "rec_empty", "pcm_bytes=0 speech_ms=%u", (unsigned)s_sm.speech_ms);
                post_ev(EV_VOICE_IDLE);
                restore_idle(now_ms);
                break;
            }
            /* 交叉校验：上行前断言「WAV 总长 == 已提交 + 44」。长度对不上就是状态机
             * 有 bug —— 这种错在真机上只能靠日志对账发现，所以专门留这个入口 */
            (void)app_buf_voice_rec_commit(total - VOICE_REC_WAV_HEADER_BYTES);
            const uint32_t dur_ms = voice_rec_duration_ms(&s_rec);
            APP_LOGI(TAG, "rec_done", "wav_bytes=%u pcm_bytes=%u dur_ms=%u preroll=%u overflow=%d",
                     (unsigned)total, (unsigned)s_rec.pcm_bytes, (unsigned)dur_ms,
                     (unsigned)s_rec.preroll_n, (int)s_rec.overflow);

            /* ---- 1. 先关麦 ----
             * 三个理由叠在一起，任何一个都足够：① 隐私 —— 上行期用户可能继续说话，
             * 而屏上已经不再显示"我在听"；② 省电与带宽 —— TLS 握手 + 320KB 上行期间
             * 采集继续只会把帧堆在环里；③ 下一轮的 preroll 不能是上行期的噪声。 */
            if (audio_mic_enabled()) {
                (void)audio_mic_enable(false);
            }

            /* ---- 2. 清候选 + 切「正在查找」----
             * 必须在**上行之前**发：候选表由 app_cand 订阅同一条事件清空，
             * 屏上也要立刻从"录音中"变成"正在查找"。反过来做的话，用户会盯着
             * 上一张照片等 2~6 秒，与"点了没反应"无法区分。 */
            post_ev(EV_SEARCH_START);

            /* ---- 3. 进 BUSY：上行期忽略唤醒、不喂音频 ----
             * 这一步不能省：uplink 会阻塞最长 6.5s，期间 voice 任务不进主循环，
             * 状态机若停在 RECORDING，`vsm_mic_wanted()` 仍为真 —— 主循环回来时
             * 会以为还在录音，把上一轮的尾巴当新一轮的句首 */
            vsm_enter_busy(&s_sm, now_ms);

            /* ---- 4. 上行（阻塞：≤ APP_NET_VOICE_DEADLINE_MS）----
             * 期间每 6.5s 才喂一次狗，wdt 是 10s，裕量 3.5s。
             * 事件（候选/没找到/没听清/网络不好）由 voice_uplink 自己发 —— 它拿着
             * 解析结果，再往回调一层只会多一次 335B 的拷贝。 */
            voice_uplink_report_t rep;
            memset(&rep, 0, sizeof(rep));
            const app_err_t uerr = voice_uplink_send(s_rec.buf, total, dur_ms, &rep);

            const uint32_t now2 = app_core_uptime_ms();
            if (uerr != APP_OK) {
                /* 参数/内部错误：voice_uplink 一个事件都没发，这里必须自己补失败态。
                 * 不补的话屏上停在「正在查找」直到下一次唤醒 —— 6.5s 白等之后
                 * 还要再喊一声，用户会认为设备坏了 */
                APP_LOGE(TAG, "uplink_internal", "err=%d", (int)uerr);
                post_ev(EV_VOICE_ERR_NET);
                vsm_enter_hold(&s_sm, now2, APP_VOICE_ERR_HOLD_MS);
                break;
            }

            /* ---- 5. 按结论决定驻留 ----
             * 「失败态一律不保持拾音」是 PRD P0-12 的要求：上面已经关麦，
             * 这里进 HOLD 保证主循环的对齐逻辑不会把它又打开。 */
            switch (rep.kind) {
                case VQR_MATCHED:
                case VQR_DEGRADED:
                    /* 有候选：等照片上屏。EV_PHOTO_READY 在 handle_flags 里结算
                     * e2e 并 restore_idle；这里给一个有界兜底，见 APP_VOICE_PHOTO_WAIT_MS */
                    vsm_enter_hold(&s_sm, now2, APP_VOICE_PHOTO_WAIT_MS);
                    break;

                case VQR_NOT_FOUND:
                    /* 「没有找到 / 换个说法」留 6s 给老人读完（PRD P0-13） */
                    vsm_enter_hold(&s_sm, now2, APP_VOICE_EMPTY_HOLD_MS);
                    break;

                case VQR_ASR_EMPTY:
                case VQR_BAD_RESP:
                case VQR_NET_FAIL:
                default:
                    /* 「没听清」3s：用户能做的事只有再说一遍，多留无益 */
                    vsm_enter_hold(&s_sm, now2, APP_VOICE_ERR_HOLD_MS);
                    break;
            }
            break;
        }

        case VSM_OUT_REC_ABORT:
            /* 取消 / 起音窗口超时 / 有效语音不足：本轮作废，屏上回那张照片，无文案 */
            post_ev(EV_VOICE_IDLE);
            restore_idle(now_ms);
            break;

        case VSM_OUT_HOLD_END:
            post_ev(EV_VOICE_IDLE);
            restore_idle(now_ms);
            break;

        default:
            break;
    }
}

/** 一帧 AFE 结果落地：唤醒判定、VAD 推进、录音追加 */
static void on_afe_frame(const afe_out_t *out, uint32_t now_ms)
{
    if (out->wake) {
        bool ignored = false;
        const vsm_out_t o = vsm_on_wake(&s_sm, now_ms, &ignored);
        if (ignored) {
            /* P0-11 遥测：上行/录音/驻留期再喊一声被忽略。这个数持续上涨说明
             * 用户不知道设备现在在干什么 —— 是文案问题，不是算法问题 */
            app_state_counter_inc(STATE_COUNTER_WAKE_IGNORED_BUSY);
        } else {
            app_state_counter_inc(STATE_COUNTER_WAKE);
            play_wake_earcon(now_ms);
        }
        apply_out(o, now_ms);
        return; /* 唤醒帧不参与 VAD：同一帧既算唤醒又算起音会让下一轮多录一次 */
    }

    if (s_sm.st != VSM_LISTENING && s_sm.st != VSM_RECORDING) {
        return;
    }

    const vsm_state_t prev = s_sm.st;
    const vsm_out_t   o    = vsm_on_frame(&s_sm, now_ms, out->speech);
    if (o == VSM_OUT_REC_ABORT && prev == VSM_LISTENING) {
        /* 起音窗口到期 = 误唤醒。屏上什么都不留（PRD A2），但这个数要记 */
        app_state_counter_inc(STATE_COUNTER_FALSE_WAKE);
    }
    apply_out(o, now_ms);

    /* 起音之后 AFE 的输出才进录音缓冲。用 AFE 处理后的信号（降噪 + AGC），
     * 与 VAD 判的是同一路 —— 否则「VAD 说有人声」和「录下来是静音」会打架，
     * 表现是后端返回 asr_empty，而现场听回放明明有声音 */
    if (s_sm.st == VSM_RECORDING && s_rec.buf != NULL) {
        if (voice_rec_append(&s_rec, out->data, out->n) == APP_ERR_NO_SPACE) {
            /* 10s 上限或缓冲满。状态机自己的 REC_MAX 会正常收尾，这里只留痕 ——
             * 若这条日志出现得比 rec_done 还频繁，说明两处上限对不上了 */
            APP_LOGW(TAG, "rec_full", "pcm_bytes=%u limit=%u", (unsigned)s_rec.pcm_bytes,
                     (unsigned)APP_VOICE_REC_PCM_MAX_BYTES);
        }
    }
}

/**
 * 一帧单声道 → carry → AFE → （按配比）fetch → on_afe_frame。
 *
 * 【真机死锁修复，2026-11-20】原实现是 `if (feed() != OK) break;`，feed 失败时
 * 连 fetch 一起跳过。而 AFE 的 FEED ringbuffer 只能由 fetch() 排空（esp-sr 报错
 * 原文坐实），于是「偶发 feed -302 → break → 不 fetch → 环永久满 → feed 永久失败」
 * 死锁，唤醒一次都不触发，carry 卡死在满值。
 *
 * 修复三条（决策在 voice_feed.c，纯逻辑可 host 测）：
 *   1. 每轮都**尝试** fetch（无论 feed 成败），fetch 成功的帧一律消化 —— 这是打破
 *      死锁的关键。但「尝试」不等于「真的调 AFE」：`afe_port_fetch()` 内部有
 *      pending 门控，攒够一个 fetch_chunk(512) 才真正取一帧（见 afe_port.c 第 7 轮）。
 *      早期版本没有门控、把 feed:fetch 绑成 1:1，环里永远只有 chunk(160) 个样本，
 *      fetch 一次都取不到（真机 fetch_ok=0 / empty 刷屏）。
 *   2. feed 失败 **不 consume carry** —— 音频留在 carry 里下一轮重试，绝不静默丢；
 *      不 break 整个循环，而是让出 1ms 后重试同一帧；
 *   3. 连续失败达阈值 → reset FEED 环 + 清 carry + 本帧止步（最后手段，避免冲掉
 *      正在识别的唤醒词；到这一步说明 AFE 确实卡死，reset 是唯一恢复路径）。
 *
 * fetch 返回值与退出条件的关系（真机复核 2026-11-20）：
 *   - fetch 返回值 `got` 每轮都判断，只决定「这一轮要不要 on_afe_frame 消化」，
 *     不参与 reset 判定 —— 消化不到数据是结果，不是 AFE 卡死的可靠信号。
 *     门控返回 TIMEOUT 是「还没攒够一帧」的正常语义，不是错误。
 *   - 退出条件只看 feed 连续失败：feed 是生产者，feed 被 AFE 拒（-302）才是环满/
 *     卡死的直接证据。因此「feed 失败 + fetch TIMEOUT」这个最坏组合由 fail_streak
 *     完整覆盖：无论 got 真假，feed 失败都走 VFD_HOLD 累加，8 次后必 reset，
 *     不会在无进展的空转里无限循环。
 */
static void feed_audio(const int16_t *mono, uint32_t now_ms)
{
    const size_t chunk = afe_port_chunk_samples();
    if (chunk == 0U) {
        return;
    }

    /* 单声道 "M"（AEC 已回退，见 afe_port.c）：直接把主麦帧推进 carry。 */
    size_t ready = voice_carry_push(&s_carry, mono, APP_AUDIO_MONO_SAMPLES, chunk);
    while (ready > 0U) {
        const app_err_t feed_ret = afe_port_feed(voice_carry_head(&s_carry));

        afe_out_t out = { .data = NULL, .n = 0U, .speech = false, .wake = false };
        const bool got = (afe_port_fetch(&out) == APP_OK); /* 每轮必 fetch：排空 FEED 环 */
        /* feed 与 fetch 解耦：fetch 吐出的是 AFE 已处理好的真实帧（此前成功 feed 进去的），
         * 无论本轮 feed 成败都要消化 —— 否则 feed 失败期间那帧里的唤醒/音频就被丢了。 */
        if (got) {
            on_afe_frame(&out, now_ms);
        }

        const voice_feed_decision_t decision = voice_feed_on_attempt(&s_feed_gate, feed_ret);
        if (decision == VFD_CONSUME) {
            /* feed 成功，音频确已进 AFE，这时才能从 carry 移除 */
            voice_carry_consume(&s_carry, chunk);
            ready--;
        } else if (decision == VFD_HOLD) {
            /* feed 失败：不 consume、不 ready--，同一帧下一轮重试。
             * 让出 1 tick，给 AFE 的 DSP 时间把刚 fetch 出来的积压处理完。 */
            vTaskDelay(1);
        } else { /* VFD_RESET_ABORT */
            APP_LOGW(TAG, "feed_reset", "streak>=%u carry=%u",
                     (unsigned)VOICE_FEED_RESET_THRESHOLD, (unsigned)s_carry.n);
            afe_port_reset_buffer();
            voice_carry_reset(&s_carry);
            ready = 0U; /* 丢弃本帧剩余 ready：carry 已清，head 无意义 */
        }
    }
}

/* ------------------------------------------------------------------------- */
/* 事件回调（prio15，5ms 期限）—— 只置标志 + notify                           */
/* ------------------------------------------------------------------------- */

static void on_event(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL) {
        return;
    }
    switch (ev->id) {
        case EV_VOICE_MUTE_TOGGLE:
            s_flag_mute_toggle = true;
            break;
        case EV_PAIR_BOUND:
            s_flag_pair_bound = true;
            break;
        case EV_PHOTO_READY:
            s_flag_photo_ready = true;
            break;
        case EV_OTA_PROGRESS:
            s_ota_percent = ev->p.u32;
            s_flag_ota    = true;
            break;
        default:
            return;
    }
    (void)app_task_notify(APP_TASK_VOICE);
}

/** 标志处理。注意全部动作都在 voice 任务上下文里，不在回调里 */
static void handle_flags(void)
{
    if (s_flag_mute_toggle) {
        s_flag_mute_toggle = false;
        (void)voice_set_muted(!s_muted);
        APP_LOGI(TAG, "mute_toggle", "muted=%d", (int)s_muted);
    }

    if (s_flag_pair_bound) {
        s_flag_pair_bound = false;
        if (s_auto_muted && s_muted) {
            /* 「未配对 = 默认静音」是隐私基调；拿到凭据说明设备已经属于这个家，
             * 这次解除只针对自动静音，不动用户手动设的静音 */
            APP_LOGI(TAG, "auto_unmute", "reason=paired");
            (void)voice_set_muted(false);
        }
    }

    if (s_flag_photo_ready) {
        s_flag_photo_ready = false;
        if (s_sm.st == VSM_HOLD) {
            /* 驻留期已经结束（照片上屏了）：不发 EV_VOICE_IDLE —— 那会把屏再切回
             * 上一张。
             *
             * e2e 遥测在这里结算，而不是在 uplink 返回时：用户感知的"多久出图"
             * 是从**他开口**（起音）到**照片画上屏**，中间还隔着一次取图与解码。
             * 在 uplink 返回时结算会把 p95 报得比实际好 1~3 秒。 */
            const uint32_t now = app_core_uptime_ms();
            if (s_sm.t_onset != 0U) {
                const uint32_t e2e = now - s_sm.t_onset;
                app_state_counter_add(STATE_COUNTER_E2E_MS_SUM, e2e);
                app_state_counter_inc(STATE_COUNTER_E2E_N);
                APP_LOGI(TAG, "hold_end", "reason=photo_ready e2e_ms=%u", (unsigned)e2e);
            } else {
                /* 没有起音时刻却有照片就绪 = 不是本轮触发的（例如命令下发）。
                 * 只留痕不计数：分母 E2E_N 与分子 E2E_MS_SUM 必须同时增减，
                 * 否则均值会被一条无关的样本拉偏 */
                APP_LOGW(TAG, "hold_end", "reason=photo_ready no_onset");
            }
            restore_idle(now);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* 任务体                                                                     */
/* ------------------------------------------------------------------------- */

/** 已上报的音频降级态，仅用于抓取翻转打日志（不参与任何判定/滞回） */
static bool s_audio_degraded_reported;

/**
 * wakenet 开关的唯一出口。
 *
 * 【2026-12-16 真机修正】原来这里把 audio_deadline 的 degraded 也作为停 wakenet
 * 的条件，真机证明是灾难：启动抖动触发降级后 dl_degraded 永久为 1（连续 50 帧
 * 正常的恢复条件在双工 I2S 节拍下永远达不到），wakenet 被永久关闭 → 喊唤醒词
 * 毫无反应 =「语音无法识别」。更糟的是，试着在 degraded 下强制恢复喂帧会让
 * esp-sr 的 WakeNet 推理踩内存 panic（afe_wn_run_single_mic Load access fault，
 * 真机 coredump 实证）。
 *
 * 修正：degraded 退化为**纯观测**（日志 + 遥测仍能看到帧节拍质量问题），
 * 不再有权关闭 wakenet。只有两个真正可靠的门控能停唤醒：OTA 擦写、状态机
 * 非 IDLE。AFE 从此保持喂帧状态连续，既不会永久失聪，也没有恢复瞬间的
 * 状态切换崩溃。deadline 降级仍是有效的诊断信号，只是不再驱动破坏性动作。
 */
static void apply_wakenet_gate(bool ota_hold)
{
    const bool want = !ota_hold && vsm_should_feed_wakenet(&s_sm);
    afe_port_wakenet(want);
}

static void voice_task(void *arg)
{
    (void)arg;

    vsm_init(&s_sm, app_core_uptime_ms());
    voice_carry_reset(&s_carry);
    preroll_reset();

    for (;;) {
        /* 每轮先喂狗：uplink 与 HOLD 都可能让本任务长时间不推进业务，
         * 这条循环本身必须证明「我还活着」 */
        (void)esp_task_wdt_reset();
        handle_flags();

        uint32_t now = app_core_uptime_ms();

        /* ---- 音频帧节拍降级：仅观测，不再停唤醒推理 ----
         * 【2026-12-16 真机修正】这里过去把 degraded 当成停 wakenet 的门控，
         * 结果启动抖动触发后永久卡死（dl_degraded=1，wakenet 永久关闭）。
         * 现在只读快照打翻转日志：dl_* 照常进遥测，工程师仍能诊断帧节拍质量，
         * 但 degraded 不再驱动任何破坏性动作。翻转日志改用 neutral 名字，
         * 避免运维看到 paused/resumed 误以为唤醒真的被停过。 */
        bool audio_degraded = false;
        audio_deadline_stats(NULL, NULL, NULL, &audio_degraded);
        if (audio_degraded != s_audio_degraded_reported) {
            s_audio_degraded_reported = audio_degraded;
            APP_LOGW(TAG, "deadline_observed",
                     "degraded=%d action=none(观测-only,不停wakenet)", (int)audio_degraded);
        }

        /* ---- OTA 期间不喂 AFE ----
         * 擦一个扇区会关 cache 并停另一核最长约 50ms，此时跑唤醒推理必然超期；
         * 而超期的表现是「唤醒偶尔没反应」，与模型问题混在一起分不开。
         * 采集照读（环里不能积压旧帧），处理全停。 */
        bool ota_hold = false;
        if (s_flag_ota) {
            if (s_ota_percent >= 100U) {
                s_flag_ota = false;
                APP_LOGI(TAG, "ota_done", "resume=wakenet");
            } else {
                ota_hold = true;
            }
        }

        /* 唯一门控是 OTA：擦写期间推理超期会和模型问题混在一起，必须停。
         * 音频降级不再停喂 —— 采集照读、AFE 状态保持连续（见上方 apply_wakenet_gate）。 */
        apply_wakenet_gate(ota_hold);
        if (ota_hold) {
            (void)audio_read_frame_mono(s_mono, APP_AUDIO_MONO_SAMPLES, NULL,
                                        APP_AUDIO_FRAME_MS);
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(APP_AUDIO_FRAME_MS));
            continue;
        }

        /* ---- 麦克风预期状态与实际状态对齐 ----
         * 「预期」只有两个来源：状态机要不要麦（BUSY/HOLD 不要）+ 用户静音。
         * 播放不再关麦：AEC 需要播放期间的真实麦克风帧，否则播报会被自己拾到。
         * 这是语音状态机这一侧唯一一处让 audio_mic_enabled() 跟随状态的地方。 */
        const bool want_mic = vsm_mic_wanted(&s_sm) && !s_muted;
        if (want_mic != audio_mic_enabled()) {
            (void)audio_mic_enable(want_mic);
        }

        /* ---- 取一帧：主麦（已降混）。AEC 已回退，不再需要播放参考通道 ---- */
        size_t got = 0U;
        const app_err_t aerr =
            audio_mic_enabled()
                ? audio_read_frame_mono(s_mono, APP_AUDIO_MONO_SAMPLES, &got,
                                        APP_AUDIO_FRAME_MS)
                : APP_ERR_INVALID_STATE;

        if (aerr != APP_OK || got < APP_AUDIO_MONO_SAMPLES) {
            /* 没有帧（麦关 / 环空 / 刚关麦）：只推进 tick —— HOLD 的到期不依赖音频，
             * 因为驻留期麦克风本来就是关的 */
            const uint32_t t = app_core_uptime_ms();
            apply_out(vsm_on_tick(&s_sm, t), t);
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(APP_AUDIO_FRAME_MS));
            continue;
        }

        /* 预录只在「等起音」时写。录音期继续写会把句首换成句中 —— 那是把
         * 用户说的第一个字丢掉的最隐蔽方式 */
        if (s_sm.st == VSM_LISTENING) {
            preroll_push(s_mono, APP_AUDIO_MONO_SAMPLES);
        }

        /* BUSY / HOLD 不喂 AFE：麦已关，没有可处理的音频 */
        if (vsm_mic_wanted(&s_sm)) {
            feed_audio(s_mono, now);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* 对外 API                                                                   */
/* ------------------------------------------------------------------------- */

/** 语音启动的最小连续内部块：8KB 任务栈 + 一档余量（内存腾挪方案 §七判据 3）。
 *  用 largest 而非 free：语音卡住的两次真机故障都是「总量够、连续块不够」。 */
#define VOICE_MIN_INTERNAL_LARGEST 16384U

app_err_t voice_start(void)
{
    if (s_started) {
        return APP_OK;
    }

    /* 运行期内存闸门：静态分档（need_voice=!need_ble）只能保证「理论上有位置」，
     * 不能保证此刻连续块还在。提前判一次，把 OOM 从「afe_init 中途失败 / 任务
     * 创建失败」变成一次可预期的降级，与 buf_missing 走同一条 mic_fault 出口。
     * 不分配、不阻塞，只是读一个计数。 */
    const size_t inner_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (inner_largest < VOICE_MIN_INTERNAL_LARGEST) {
        APP_LOGW(TAG, "mem_gate_skip", "largest=%u need=%u",
                 (unsigned)inner_largest, (unsigned)VOICE_MIN_INTERNAL_LARGEST);
        (void)app_state_set_mic_fault(true);
        return APP_ERR_NO_MEM;
    }

    s_rec_buf = app_buf_voice_rec(&s_rec_cap);
    if (s_rec_buf == NULL) {
        /* 池没拿到 = 语音入口整域降级：屏上常驻「麦克风不可用 · 请重启相框」，
         * 照片 / 命令 / OTA 全部照旧。语音是增量入口，不是主链路 */
        APP_LOGE(TAG, "buf_missing", "need=%u", (unsigned)APP_BUF_VOICE_REC_BYTES);
        (void)app_state_set_mic_fault(true);
        return APP_ERR_VOICE_BUF;
    }

    const app_err_t aerr = afe_port_init();
    if (aerr != APP_OK) {
        APP_LOGE(TAG, "afe_init_fail", "err=%d", (int)aerr);
        (void)app_state_set_mic_fault(true);
        return aerr;
    }

    /* ---- 静音偏好 ----
     * NVS 有记录就听用户的；没有记录时默认「未配对 = 静音」。
     * 这条默认值就是隐私基调：拆箱第一天设备还不属于这个家，麦不该开着。 */
    bool found = false;
    bool muted = load_muted_pref(&found);
    if (!found) {
        muted         = !net_is_paired();
        s_auto_muted  = muted;
        APP_LOGI(TAG, "mute_default", "muted=%d paired=%d", (int)muted, (int)net_is_paired());
    } else {
        APP_LOGI(TAG, "mute_pref", "muted=%d", (int)muted);
    }
    s_muted = muted;
    (void)app_state_set_muted(s_muted);
    (void)audio_mic_enable(!s_muted);

    static const app_event_id_t subs[] = {
        EV_VOICE_MUTE_TOGGLE,
        EV_PAIR_BOUND,
        EV_OTA_PROGRESS,
        EV_PHOTO_READY,
    };
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        if (app_event_subscribe(subs[i], on_event, NULL) != APP_OK) {
            APP_LOGW(TAG, "subscribe_fail", "event=%d", (int)subs[i]);
        }
    }

    vsm_init(&s_sm, app_core_uptime_ms());
    voice_carry_reset(&s_carry);
    s_last_earcon_ms = 0U;
    voice_feed_gate_init(&s_feed_gate);
    preroll_reset();
    (void)voice_rec_begin(&s_rec, s_rec_buf, s_rec_cap);

    const app_err_t terr = app_task_create(APP_TASK_VOICE, voice_task, NULL);
    if (terr != APP_OK) {
        APP_LOGE(TAG, "task_fail", "err=%d", (int)terr);
        afe_port_deinit();
        (void)app_state_set_mic_fault(true);
        return terr;
    }

    s_started = true;
    APP_LOGI(TAG, "ready",
             "muted=%d chunk=%u cap=%u onset=%ums silence=%ums max=%ums min_speech=%ums "
             "preroll=%ums",
             (int)s_muted, (unsigned)afe_port_chunk_samples(), (unsigned)s_rec_cap,
             (unsigned)APP_VOICE_ONSET_WINDOW_MS, (unsigned)APP_VOICE_SILENCE_END_MS,
             (unsigned)APP_VOICE_REC_MAX_MS, (unsigned)APP_VOICE_MIN_SPEECH_MS,
             (unsigned)APP_VOICE_PREROLL_MS);
    return APP_OK;
}

app_err_t voice_set_muted(bool muted)
{
    /* 先动硬件再改状态：开麦失败时不能对外宣称"已取消静音"，
     * 用户看到图标变了、对着设备说话却什么都没发生，是最没线索的一种故障 */
    const app_err_t err = audio_mic_enable(!muted);
    if (err != APP_OK && err != APP_ERR_INVALID_STATE) {
        APP_LOGW(TAG, "mic_fail", "muted=%d err=%d", (int)muted, (int)err);
        return err;
    }

    s_muted      = muted;
    s_auto_muted = false; /* 显式动作之后不再算「因未配对自动静音」 */
    (void)app_state_set_muted(muted);

    /* NVS 写入在毫秒级，会短暂阻塞调用者。可接受：这是用户点一下才发生的动作，
     * 而采集环有 320ms 余量吸收它（实测单次 commit ~20ms） */
    save_muted_pref(muted);

    app_event_t ev = { .id = EV_VOICE_MUTED, .len = sizeof(int32_t) };
    ev.p.i32 = muted ? 1 : 0;
    (void)app_event_post(&ev);

    APP_LOGI(TAG, "muted", "value=%d mic=%d", (int)muted, (int)audio_mic_enabled());
    return APP_OK;
}

bool voice_is_muted(void)
{
    return s_muted;
}

app_err_t voice_status(voice_status_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    app_state_t st;
    const bool  have_state = (app_state_get(&st) == APP_OK);

    out->started     = s_started;
    out->muted       = s_muted;
    out->mic_enabled = audio_mic_enabled();
    out->auto_muted  = s_auto_muted;
    out->state_muted = have_state ? st.muted : false;
    out->mic_fault   = have_state ? st.mic_fault : false;
    out->aec         = afe_port_aec_enabled();
    out->buf_ok      = (s_rec_buf != NULL);
    out->buf_cap     = (uint32_t)s_rec_cap;
    out->state       = (uint8_t)s_sm.st;
    out->rec_bytes   = (uint32_t)s_rec.pcm_bytes;
    out->rec_ms      = voice_rec_duration_ms(&s_rec);
    out->speech_ms   = s_sm.speech_ms;
    out->silent_ms   = s_sm.silence_ms;
    return APP_OK;
}

app_err_t voice_submit_text(const char *text)
{
    /* 文字入口与语音共享同一条检索内核（PRD：文字输入是语音的等价降级入口）。
     * 走 net_search（`/v1/devices/dialog/query`）而不是给 voice/query 造一段假 WAV：
     * 后者要付一整次 ASR 的钱，而且识别出来的文本未必等于用户输入的那句。
     *
     * 这里**不碰状态机**：调用方是控制台（prio 1 的调试任务），不是语音链路。
     * 语音链路的记录（起音/驻留/静音）与一次文字检索无关，混进来只会让
     * 「e2e 均值」里混进不是语音的样本。 */
    voice_uplink_report_t rep;
    return voice_uplink_submit_text(text, &rep);
}
