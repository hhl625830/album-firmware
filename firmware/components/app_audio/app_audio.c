/**
 * app_audio.c — ES8389 采集 + 播放通路（BSP audio_adc / audio_dac + esp_codec_dev）
 *
 * 为什么录音要独立任务：I2S 是硬实时（20ms 一帧），错过一期就丢帧。voice 那边
 * 要做 AFE / 唤醒 / 上传，任何一次阻塞都会把音频撕出空洞。所以 audio_in 独占
 * `esp_codec_dev_read()`，把帧推进 16 帧环形缓冲；所有消费者只读环，不碰 I2S。
 *
 * 为什么默认不 open codec：产品契约是「上电静音、唤醒前音频不出端」。
 * `esp_codec_dev_close()` 之后 ES8389 的 ADC 通路是真的关掉了；只在软件里丢帧
 * 不算关麦 —— 那只是不上传，麦克风仍在工作。
 *
 * 为什么用 BSP 的 audio_adc / audio_dac 而不是自己配 I2S：MCLK 未接线（GPIO2 未接）、
 * slot 宽度与通道掩码都固化在板级描述里（adc_channel_mask="0111"，RE/FR/FL）。自己抄
 * 一份引脚与时钟参数，换板或 BSP 升版时两处会给出不同答案，且没有任何地方会报错。
 * 播放侧同理：板级 `audio_dac` 设备持有 PA（GPIO7，active=1）与 ES8389 DAC 配置，
 * 只有它会拉高 PA —— 自己写 GPIO 会绕过 BSP 的 PA 时序与增益。
 *
 * 播放为什么也要独立任务（audio_out，核 1 prio 21）：`esp_codec_dev_write` 阻塞在
 * I2S TX DMA 上，写入节奏就是 20ms 抽样节拍。让调用者（控制台 prio1 / 以后 TTS 的
 * 任务）自己写，任何一次抢占都会把 DMA 饿空 → 断音；audio_out 排在所有业务任务之前，
 * 只按 20ms 帧喂数（任务表里这一行本来就冻结着，此前从未创建）。
 *
 * 「AEC 全双工回采」：ES8389 的 mute（reg0x20）与 bias（0x61/0x64/0x03/0x00）是
 * **整芯片级**，而 audio_adc / audio_dac 是同一颗芯片上的两个 BSP 实例。播放期间
 * **不再关麦**：DAC open 只做 bias_on + unmute（与 ADC 已开状态一致），于是麦克风帧
 * 与 I2S TX 播放帧同时存在，AFE 才能拿到真回采参考。关 DAC 会把整芯片重新 mute/standby，
 * 因此播放任务在 close 之后立刻重建 ADC 的 bias/unmute（`mic_restore_after_dac()`），
 * 这段 ~70ms 空窗由 voice 侧 carry + afe reset 门控吸收。
 *
 * 回采的 R 信号是**写进 I2S TX 的那份 PCM 本身**，按 20ms 绝对时隙存进参考环；
 * audio_in 取采集帧时按同一时隙取回，交给 voice 拼成 "MR" 交织帧。无播放时全零。
 *
 * 降级：audio_adc 失败 → audio_init 返回错误（录音是主链路）；audio_dac 失败 → 只告警，
 * 麦克风照常用，播放接口返回 APP_ERR_NOT_SUPPORTED。
 */
#include "app_audio.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>

#include "app_key.h"
#include "audio_deadline.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_core.h"

#include "dev_audio_codec.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"

static const char *TAG = "app_audio";

/** 采集帧 = 2 通道 × 320 samples = 640 samples / 1280B（交织） */
#define AUDIO_FRAME_SAMPLES APP_AUDIO_FRAME_SAMPLES_2CH

/** 采集增益（dB）。30dB 取自 BSP 官方 record 示例；实测电平后若削顶或过低再调，
 * 别在代码里写死一个「看起来合理」的数。 */
#define AUDIO_IN_GAIN_DB 30

/** 未开麦时的空转等待上限。200ms 而不是 50ms：静默期每秒唤醒次数从 20 降到 5，
 * 而唤醒延迟由 app_task_notify 兜底 —— 开麦那一侧置完 s_mic_state=ON 会立刻通知本任务，
 * 不靠轮询发现，所以拉长空转周期不会吃掉用户说话的头几个字。
 * WDT=10s，200ms 一次 reset 留足余量；开麦后仍走 20ms 帧节拍，不受此值影响。 */
#define AUDIO_IDLE_POLL_MS 200U

/** 播放尾部补静音的帧数：I2S TX DMA 默认 6×240 帧 @16kHz ≈ 90ms，写到 6 帧（120ms）
 * 零样本后，最后一段音频一定已经被 I2S 发完（队列里剩的全是零），此时关通道/关 PA
 * 不会把尾音切掉；同时零样本也让关断没有爆音。 */
#define AUDIO_PLAY_DRAIN_FRAMES 6U
/** 提交后等待 audio_out 收尾的轮询周期（不是播放节拍：播放由 I2S DMA 阻塞天然定速） */
#define AUDIO_PLAY_POLL_MS 5U
/** timeout_ms=0 时的余量：覆盖开 DAC（I2C 配置）+ 120ms 排空 + 关 DAC(70ms standby) */
#define AUDIO_PLAY_MARGIN_MS 500U
/** 麦克风状态迁移的有界等待（一次 close 含 40ms 帧清空 + 70ms standby） */
#define AUDIO_MIC_WAIT_TRIES 80
#define AUDIO_MIC_WAIT_MS    5U

static esp_codec_dev_handle_t s_dev;
static esp_codec_dev_handle_t s_dac_dev;
static bool                   s_dac_ready;
static SemaphoreHandle_t      s_frame_sem;

/* ---- 麦克风状态机 + 播放控制（共用一把自旋锁） ----
 * 为什么 mic 状态与 play_pending 必须在同一个临界区里判定：开麦（audio_mic_enable(true)）
 * 要在锁内检查 s_play_pending，禁止「播放提交前 voice 刚判完 want_mic=true，播放开始后
 * 才进 audio_mic_enable」这个窗口把麦重新打开 —— ES8389 的 mute/bias 是整芯片级。 */
typedef enum {
    AUDIO_MIC_OFF = 0,
    AUDIO_MIC_OPENING,
    AUDIO_MIC_ON,
    AUDIO_MIC_CLOSING,
} audio_mic_state_t;
static volatile audio_mic_state_t s_mic_state = AUDIO_MIC_OFF;
static portMUX_TYPE              s_ctl_mux   = portMUX_INITIALIZER_UNLOCKED;

typedef enum { AUDIO_PLAY_SRC_NONE = 0, AUDIO_PLAY_SRC_PCM, AUDIO_PLAY_SRC_TONE } audio_play_src_t;
static volatile bool    s_play_pending;
static volatile bool    s_play_stop_req;
static volatile bool    s_play_dac_open;
static volatile bool    s_scan_busy; /* 多通道自检占用采集通路（暂停业务格式） */
static volatile uint8_t s_volume_pct = APP_AUDIO_VOLUME_DEFAULT;
/* 播放完成握手用「作业序号」而不是「pending==false + 单份结果」：
 * 第一个调用者刚放行、第二个调用者立刻提交下一段时，单份结果会被覆盖，
 * 第一个等待者可能拿到第二段的返回值。done_seq==my_seq 才属于本次调用。 */
static uint32_t       s_job_seq;
static uint32_t       s_done_seq;
static volatile app_err_t s_done_result;
static audio_play_src_t s_job_src;
static const int16_t   *s_job_pcm;
static size_t           s_job_samples;
static uint32_t         s_job_freq_hz;
static uint64_t         s_job_deadline_us;

static void audio_out_task(void *arg);

static audio_mic_state_t mic_state_get(void)
{
    taskENTER_CRITICAL(&s_ctl_mux);
    const audio_mic_state_t st = s_mic_state;
    taskEXIT_CRITICAL(&s_ctl_mux);
    return st;
}

static void mic_state_set(audio_mic_state_t st)
{
    taskENTER_CRITICAL(&s_ctl_mux);
    s_mic_state = st;
    taskEXIT_CRITICAL(&s_ctl_mux);
}

/* 环形缓冲放内部 RAM：PSRAM 走 cache，突发访问抖动可达数十微秒，
 * 20ms 帧的余量经不起把这种抖动放大到读端。10KB 静态占用可接受。 */
/* 【热路径 IRAM 裁定，2026-11-26】数据（本环）已在内部 RAM，数据访问无 cache miss。
 * 代码段（ring_push / audio_in_task）**刻意不做 IRAM_ATTR**：
 *   - 这段代码很短且是热循环，flash cache 命中率极高，一次 miss 几微秒相对 20ms
 *     帧周期是 <0.1% 量级，不构成抖动源；
 *   - IRAM 容量紧张（语音就因 32KB 内部 RAM 不够而 VOICE_ENABLED=0），再往 IRAM 塞
 *     代码会挤占 I2S DMA 描述符与实时域大栈的连续内存；
 *   - 真正的抖动源是 esp_codec_dev_read 的 DMA 等待与硬件节拍，那是 BSP 库、动不了。
 * 结论：代码段 cache miss 不是本链路抖动主因，不 IRAM 化。最坏执行时间（WCET）留待
 * 真机用逻辑分析仪实测（M0 验收），不在此凭估计标注。 */
static int16_t      s_ring[APP_AUDIO_RING_FRAMES][AUDIO_FRAME_SAMPLES];
static int16_t      s_ring_ref[APP_AUDIO_RING_FRAMES][APP_AUDIO_MONO_SAMPLES];
static uint32_t     s_head;
static uint32_t     s_count;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* ---- AEC 参考环（写者 audio_out，读者 audio_in，按时隙号配对）----
 * 每槽 320 个 int16 = 640B，16 槽共 10KB。放在内部 RAM：实时域读端不能吃 PSRAM cache miss。
 * s_ref_slot[] 是 seqlock 的序号：写端先标 EMPTY、 memcpy 完再写时隙号；读端看到
 * EMPTY 或两次读到的时隙号不一致就当这一槽无效。640B 的 memcpy 不需要关中断。 */
#define AEC_REF_EMPTY UINT32_MAX
#define AEC_20MS_SLOT_US (APP_AUDIO_FRAME_MS * 1000U)
static int16_t      s_aec_ref[APP_AUDIO_AEC_REF_SLOTS][APP_AUDIO_MONO_SAMPLES];
static volatile uint32_t s_aec_ref_slot[APP_AUDIO_AEC_REF_SLOTS];
static uint32_t     s_aec_ref_wr;

static uint32_t aec_slot_now(void)
{
    return (uint32_t)((uint64_t)esp_timer_get_time() / AEC_20MS_SLOT_US);
}

/** 播放任务写一帧参考。slot 是生成这一帧时取的时隙号，必须在写 I2S 之前调用 */
static void aec_ref_put(uint32_t slot, const int16_t *mono)
{
    const uint32_t i = s_aec_ref_wr % APP_AUDIO_AEC_REF_SLOTS;
    s_aec_ref_wr++;
    s_aec_ref_slot[i] = AEC_REF_EMPTY;
    memcpy(s_aec_ref[i], mono, APP_AUDIO_MONO_SAMPLES * sizeof(int16_t));
    s_aec_ref_slot[i] = slot;
}

/**
 * 采集任务按时隙取回参考：允许当拍或前一拍（两个任务各自 20ms 节拍，边界会差一拍）。
 * 时隙对不上就填零：AEC 要的是连续时间基，绝不能把旧播放帧当"现在正在放的音频"。
 */
static void aec_ref_take(uint32_t slot, int16_t *out)
{
    bool found = false;
    for (uint32_t k = 0U; k < APP_AUDIO_AEC_REF_SLOTS; k++) {
        const uint32_t stored = s_aec_ref_slot[k];
        if (stored == AEC_REF_EMPTY || stored > slot || (slot - stored) > 1U) {
            continue;
        }
        int16_t tmp[APP_AUDIO_MONO_SAMPLES];
        memcpy(tmp, s_aec_ref[k], sizeof(tmp));
        if (s_aec_ref_slot[k] != stored) {
            continue; /* 写端正在改这一槽，下一轮再用 */
        }
        memcpy(out, tmp, sizeof(tmp));
        found = true;
        break;
    }
    if (!found) {
        memset(out, 0, APP_AUDIO_MONO_SAMPLES * sizeof(int16_t));
    }
}

static void aec_ref_reset(void)
{
    for (uint32_t i = 0U; i < APP_AUDIO_AEC_REF_SLOTS; i++) {
        s_aec_ref_slot[i] = AEC_REF_EMPTY;
    }
    s_aec_ref_wr = 0U;
}

/* ---- 帧节拍期限看门狗 ----
 * TWDT（10s）证明任务「还活着」，这个证明帧「没迟到」。I2S 每 20ms 出一帧，若抖动
 * 超 ±2ms 但任务没卡死，看门狗抓不到，用户却已经听到断音。判定逻辑在 audio_deadline.c
 * （纯 libc，host 可测），这里只喂 esp_timer 时间戳。
 * 阈值：连续 5 帧（100ms）违规才降级，避免单帧毛刺误报；连续 50 帧（1s）正常才解除，
 * 避免恢复期反复翻转。降级动作目前只有日志 + 计数进遥测 —— AFE 重载等动作等语音启用
 * 后再接（VOICE_ENABLED=0 时没有可降级的目标）。 */
static const audio_deadline_cfg_t s_deadline_cfg = {
    APP_AUDIO_FRAME_MS * 1000U, /* expect_us = 20000 */
    2000U,                      /* tol_us = ±2ms */
    2U,                         /* warmup_frames：开麦起振前 2 帧不判 */
    5U,                         /* degrade_after：连续 5 帧违规降级 */
    50U,                        /* recover_after：连续 50 帧正常恢复 */
};
static audio_deadline_t s_deadline;
static bool             s_deadline_degraded; /* observe 返回值的镜像，用于捕捉「翻转」 */

static void ring_reset(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_head = 0;
    s_count = 0;
    taskEXIT_CRITICAL(&s_mux);

    if (s_frame_sem != NULL) {
        (void)xSemaphoreTake(s_frame_sem, 0);
    }
    /* 关麦期间播放参考必须一起作废：旧时隙的播放帧不能被下次开麦当作"现在正在放" */
    aec_ref_reset();
}

/**
 * 推一帧进环（采集 2 路交织 + 同一时隙的 AEC 参考单声道）。
 * 满了丢最旧的一帧（读端跟不上是读端的问题，不能把整环倒掉）
 */
static bool ring_push(const int16_t *frame, const int16_t *ref)
{
    bool     overflow = false;
    uint32_t tail;

    /* 第一步只动索引，不搬数据：满环时先把 head 前移一格，让这个槽变成
     * 「谁都不读的孤儿」，随后的 640B memcpy 才能放到临界区外 —— 实时域里
     * 关中断搬一帧太久。 */
    taskENTER_CRITICAL(&s_mux);
    if (s_count == APP_AUDIO_RING_FRAMES) {
        s_head = (s_head + 1U) % APP_AUDIO_RING_FRAMES;
        s_count--;
        overflow = true;
    }
    tail = (s_head + s_count) % APP_AUDIO_RING_FRAMES;
    taskEXIT_CRITICAL(&s_mux);

    /* 该槽既不在 head..head+count-1 内，也没有第二个写者会抢（写者只有一个） */
    memcpy(s_ring[tail], frame, APP_AUDIO_FRAME_BYTES_2CH);
    if (ref != NULL) {
        memcpy(s_ring_ref[tail], ref, APP_AUDIO_MONO_SAMPLES * sizeof(int16_t));
    } else {
        memset(s_ring_ref[tail], 0, APP_AUDIO_MONO_SAMPLES * sizeof(int16_t));
    }

    taskENTER_CRITICAL(&s_mux);
    s_count++;
    taskEXIT_CRITICAL(&s_mux);

    (void)xSemaphoreGive(s_frame_sem);
    return overflow;
}

/** audio_in 任务体（核 1 / prio 22 / 看门狗已由任务表订阅） */
static void audio_in_task(void *arg)
{
    (void)arg;

    int16_t  frame[AUDIO_FRAME_SAMPLES];
    uint32_t fails = 0;

    for (;;) {
        /* 未开麦时也必须喂狗：这条循环 10s 内会转很多圈，漏掉 reset 的表现是
         * 「一开麦就 panic」，与真正的死锁混在一起没法区分 */
        (void)esp_task_wdt_reset();

        if (s_mic_state != AUDIO_MIC_ON) {
            /* 计数型任务通知：被 app_task_notify 唤醒时立刻返回，无人通知则最多
             * 睡 AUDIO_IDLE_POLL_MS。醒来先喂狗（循环顶已喂），再复查状态。
             * pdTRUE 清计数，避免历史通知让后续静默期空转。 */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(AUDIO_IDLE_POLL_MS));
            continue;
        }

        const esp_err_t err = esp_codec_dev_read(s_dev, frame, sizeof(frame));
        if (err != ESP_CODEC_DEV_OK) {
            fails++;
            /* I2S 失败打乱节拍：重同步掉基准，否则恢复后的第一帧会把「失败停掉的
             * 这段时间」误判成一次迟到（见 audio_deadline.h resync） */
            audio_deadline_resync(&s_deadline);
            /* 只打第 1 次与每 50 次：I2S 失败往往持续，逐帧打会把串口淹掉，
             * 反而看不见第一次失败的时间点 */
            if (fails == 1U || (fails % 50U) == 0U) {
                APP_LOGW(TAG, "read_fail", "err=%d n=%u", (int)err, (unsigned)fails);
            }
            vTaskDelay(pdMS_TO_TICKS(APP_AUDIO_FRAME_MS));
            continue;
        }
        fails = 0;

        /* AEC 回采按绝对 20ms 时隙配对；参考帧取不到（无播放/错位）就全零 */
        const uint32_t slot = aec_slot_now();
        int16_t ref[APP_AUDIO_MONO_SAMPLES];
        aec_ref_take(slot, ref);

        /* 帧节拍判定：只在这条「帧确实到了」的路径上喂时间戳 */
        const bool degraded = audio_deadline_observe(&s_deadline, (uint64_t)esp_timer_get_time());
        if (degraded != s_deadline_degraded) {
            s_deadline_degraded = degraded;
            if (degraded) {
                APP_LOGW(TAG, "deadline_degraded", "viol=%" PRIu32 " late=%" PRIu32 " early=%" PRIu32,
                         s_deadline.violations, s_deadline.late_count, s_deadline.early_count);
            } else {
                APP_LOGI(TAG, "deadline_recovered", "viol=%" PRIu32, s_deadline.violations);
            }
        }

        if (ring_push(frame, ref)) {
            /* 溢出是「读端太慢」的唯一直接证据，只在发生的那一帧报一次 */
            app_event_t ev = { .id = EV_AUDIO_OVERFLOW, .len = sizeof(int32_t) };
            ev.p.i32 = (int32_t)APP_AUDIO_RING_FRAMES;
            (void)app_event_post(&ev);
        }
    }
}

/* V1.3 T04：VOL± 物理键经 EV_KEY_ACTION 调音量。步进只改一个静态字节，
 * 不分配、不加锁 —— app_audio 属实时域，check_fw_rt.sh 会拦下堆分配与 mutex。 */
static void on_key_action(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_KEY_ACTION || ev->len < 2U) {
        return;
    }
    const uint8_t cur = s_volume_pct;
    uint8_t       want = cur;
    if (ev->p.raw[0] == (uint8_t)APP_KEY_VOL_UP) {
        const unsigned v = (unsigned)cur + APP_KEY_VOL_STEP_PCT;
        want = (v > 100U) ? 100U : (uint8_t)v;
    } else if (ev->p.raw[0] == (uint8_t)APP_KEY_VOL_DOWN) {
        want = (cur < APP_KEY_VOL_STEP_PCT) ? 0U : (uint8_t)(cur - APP_KEY_VOL_STEP_PCT);
    } else {
        return; /* MODE / SET 不属于音量 */
    }
    /* 音量唯一真源在 audio_set_volume()（它负责写 s_volume_pct 并在播放中写硬件） */
    (void)audio_set_volume(want);
}

app_err_t audio_init(void)
{
    if (s_dev != NULL) {
        return APP_OK;
    }

    esp_err_t err = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
    if (err != ESP_OK) {
        APP_LOGE(TAG, "adc_init_fail", "err=%d", (int)err);
        return APP_ERR_CODEC;
    }

    dev_audio_codec_handles_t *h = NULL;
    err = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_ADC, (void **)&h);
    if (err != ESP_OK || h == NULL || h->codec_dev == NULL) {
        APP_LOGE(TAG, "adc_handle_fail", "err=%d", (int)err);
        return APP_ERR_CODEC;
    }
    s_dev = h->codec_dev;

    s_frame_sem = xSemaphoreCreateCounting(APP_AUDIO_RING_FRAMES, 0);
    if (s_frame_sem == NULL) {
        APP_LOGE(TAG, "sem_fail", "");
        s_dev = NULL;
        return APP_ERR_NO_MEM;
    }

    audio_deadline_init(&s_deadline, &s_deadline_cfg);
    s_deadline_degraded = false;

    /* VOL± 走事件总线：app_key 只在 app_core，不能反向依赖 app_audio 调音量 */
    (void)app_event_subscribe(EV_KEY_ACTION, on_key_action, NULL);

    /* 任务建在这里而不是 app_main：采集任务是否存在只取决于 codec 可不可用，
     * 让 app_main 记住「audio 成功后再建任务」等于把装配规则散到两个文件 */
    const app_err_t terr = app_task_create(APP_TASK_AUDIO_IN, audio_in_task, NULL);
    if (terr != APP_OK) {
        APP_LOGE(TAG, "task_fail", "err=%d", (int)terr);
        return terr;
    }

    /* ---- 播放侧（audio_dac）降级初始化 ----
     * audio_adc 已成功，播放侧失败只告警：麦克风/语音主链路不能因为喇叭坏了而陪葬。
     * 板级 audio_dac 与 audio_adc 是同一颗 ES8389 的两个设备实例（I2S port 0 的 TX/RX
     * 配对通道由 periph_i2s 共享），init 阶段只建对象与一次芯片复位，不会拉高 PA。 */
    esp_err_t derr = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
    dev_audio_codec_handles_t *dh = NULL;
    if (derr == ESP_OK) {
        derr = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_DAC, (void **)&dh);
    }
    if (derr == ESP_OK && dh != NULL && dh->codec_dev != NULL) {
        s_dac_dev = dh->codec_dev;
    } else {
        APP_LOGW(TAG, "dac_unavailable", "err=%d", (int)derr);
    }
    if (s_dac_dev != NULL) {
        /* 播放任务只在 DAC 可用时创建（未创建时任务表句柄为 NULL，notify 会安全失败） */
        const app_err_t oerr = app_task_create(APP_TASK_AUDIO_OUT, audio_out_task, NULL);
        if (oerr != APP_OK) {
            APP_LOGE(TAG, "task_fail_out", "err=%d", (int)oerr);
            s_dac_dev = NULL;
        } else {
            s_dac_ready = true;
        }
    }

    APP_LOGI(TAG, "ready", "rate=%u ch=%u frame_bytes=%u ring=%u gain_db=%d dac=%d vol=%u",
             (unsigned)APP_AUDIO_RATE_HZ, (unsigned)APP_AUDIO_CHANNELS, (unsigned)APP_AUDIO_FRAME_BYTES_2CH,
             (unsigned)APP_AUDIO_RING_FRAMES, AUDIO_IN_GAIN_DB, (int)s_dac_ready,
             (unsigned)s_volume_pct);
    return APP_OK;
}

/**
 * 按业务格式（16k / 2ch / 16bit）打开 ADC 并接好增益与采集环。状态迁移由调用方负责。
 *
 * `reset_ring=false` 只给「播放关 DAC 后重建 ADC」这一条路用：那段时间采集帧还在环里，
 * voice 可能正等着消费，清掉等于把播报结束前的最后几十毫秒人声弄丢（词尾被吃掉）。
 */
static app_err_t mic_hw_open_mono(bool reset_ring)
{
    /* 16k / 2 通道 / 16bit：与 AFE 输入格式一致。esp_codec_dev 会把 BSP 里
     * 48k stereo 的 I2S 重配成这三项，所以不能假设板级描述就是采集格式 ——
     * 板级描述只说明硬件怎么接，不说明这一路业务要用什么格式。 */
    esp_codec_dev_sample_info_t fs = {
        .sample_rate     = APP_AUDIO_RATE_HZ,
        .channel         = APP_AUDIO_CHANNELS,
        .bits_per_sample = 16,
    };
    esp_err_t err = esp_codec_dev_open(s_dev, &fs);
    if (err != ESP_CODEC_DEV_OK) {
        APP_LOGE(TAG, "open_fail", "err=%d", (int)err);
        return APP_ERR_CODEC;
    }
    err = esp_codec_dev_set_in_gain(s_dev, AUDIO_IN_GAIN_DB);
    if (err != ESP_CODEC_DEV_OK) {
        /* 增益失败不致命：能拿到帧就说明通路通，只是幅度可能偏小 */
        APP_LOGW(TAG, "gain_fail", "err=%d gain_db=%d", (int)err, AUDIO_IN_GAIN_DB);
    }
    if (reset_ring) {
        ring_reset();
    }
    /* 开麦重新起振：重同步期限看门狗，避免把「停读这段时间」算进下一次节拍 */
    audio_deadline_resync(&s_deadline);
    s_deadline_degraded = false;
    return APP_OK;
}

app_err_t audio_mic_enable(bool enable)
{
    if (s_dev == NULL) {
        return APP_ERR_INVALID_STATE;
    }

    if (enable) {
        /* AEC 全双工：播放期间允许开麦（这才有真实回采样本）。只有多通道自检会占用
         * 采集通路，仍在这个临界区里挡住，避免扫描格式与业务格式互相踩。 */
        for (int i = 0; i < AUDIO_MIC_WAIT_TRIES; i++) {
            bool claimed = false;
            bool done    = false;
            bool busy    = false;
            taskENTER_CRITICAL(&s_ctl_mux);
            if (s_scan_busy) {
                busy = true;
            } else if (s_mic_state == AUDIO_MIC_ON || s_mic_state == AUDIO_MIC_OPENING) {
                done = true;
            } else if (s_mic_state == AUDIO_MIC_OFF) {
                s_mic_state = AUDIO_MIC_OPENING;
                claimed     = true;
            }
            taskEXIT_CRITICAL(&s_ctl_mux);

            if (busy) {
                return APP_ERR_BUSY;
            }
            if (done) {
                return APP_OK;
            }
            if (claimed) {
                const app_err_t err = mic_hw_open_mono(true);
                if (err != APP_OK) {
                    mic_state_set(AUDIO_MIC_OFF);
                    return err;
                }
                mic_state_set(AUDIO_MIC_ON);
                /* 唤醒空转中的采集任务：本函数在调用方任务里跑，audio_in 可能正睡在
                 * 200ms 通知等待里。不通知就要等它自然醒来，丢掉用户说话的开头。 */
                (void)app_task_notify(APP_TASK_AUDIO_IN);
                APP_LOGI(TAG, "mic_on", "rate=%u ch=%u bits=16", (unsigned)APP_AUDIO_RATE_HZ,
                         (unsigned)APP_AUDIO_CHANNELS);
                return APP_OK;
            }
            /* 正在 CLOSING：等它关完再开（有界，单次关麦含 40ms+70ms 延迟） */
            vTaskDelay(pdMS_TO_TICKS(AUDIO_MIC_WAIT_MS));
        }
        return APP_ERR_TIMEOUT;
    }

    /* 关麦：ON→CLOSING（唯一执行者），其余状态等对方收尾或直接返回。
     * 先停读再关 codec：反过来会让正在 read 的任务拿到「codec 已关闭」的错误，
     * 那条错误与真掉帧在日志里分不开。 */
    for (int i = 0; i < AUDIO_MIC_WAIT_TRIES; i++) {
        bool claimed = false;
        taskENTER_CRITICAL(&s_ctl_mux);
        if (s_mic_state == AUDIO_MIC_ON) {
            s_mic_state = AUDIO_MIC_CLOSING;
            claimed     = true;
        }
        taskEXIT_CRITICAL(&s_ctl_mux);

        if (claimed) {
            vTaskDelay(pdMS_TO_TICKS(APP_AUDIO_FRAME_MS * 2U));
            ring_reset();
            const esp_err_t err = esp_codec_dev_close(s_dev);
            mic_state_set(AUDIO_MIC_OFF);
            APP_LOGI(TAG, "mic_off", "err=%d", (int)err);
            return APP_OK;
        }
        if (mic_state_get() == AUDIO_MIC_OFF) {
            return APP_OK; /* 本就关着，或另一个任务刚关完 */
        }
        /* OPENING / CLOSING：等它变成 ON/OFF 再复查 */
        vTaskDelay(pdMS_TO_TICKS(AUDIO_MIC_WAIT_MS));
    }
    return APP_ERR_TIMEOUT;
}

bool audio_mic_enabled(void)
{
    return mic_state_get() == AUDIO_MIC_ON;
}

uint32_t audio_ring_depth(void)
{
    uint32_t depth;
    taskENTER_CRITICAL(&s_mux);
    depth = s_count;
    taskEXIT_CRITICAL(&s_mux);
    return depth;
}

void audio_deadline_stats(uint32_t *violations, uint32_t *late_count, uint32_t *early_count,
                          bool *degraded)
{
    if (violations != NULL) {
        *violations = s_deadline.violations;
    }
    if (late_count != NULL) {
        *late_count = s_deadline.late_count;
    }
    if (early_count != NULL) {
        *early_count = s_deadline.early_count;
    }
    if (degraded != NULL) {
        *degraded = s_deadline_degraded;
    }
}

/** 从环里原子地取一帧（可选同时取 AEC 参考）。两个输出不得重叠 */
static app_err_t ring_pop(int16_t *buf, int16_t *ref, uint32_t timeout_ms)
{
    TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        if (xSemaphoreTake(s_frame_sem, ticks) != pdPASS) {
            return APP_ERR_TIMEOUT;
        }

        bool ok = false;
        taskENTER_CRITICAL(&s_mux);
        if (s_count > 0U) {
            memcpy(buf, s_ring[s_head], APP_AUDIO_FRAME_BYTES_2CH);
            if (ref != NULL) {
                memcpy(ref, s_ring_ref[s_head], APP_AUDIO_MONO_SAMPLES * sizeof(int16_t));
            }
            s_head = (s_head + 1U) % APP_AUDIO_RING_FRAMES;
            s_count--;
            ok = true;
        }
        taskEXIT_CRITICAL(&s_mux);

        if (ok) {
            return APP_OK;
        }
        /* 计数信号量与环可能不同步（关麦时被 ring_reset 清过）：继续等，
         * 但不再给新的超时 —— 下一次空转就直接超时返回，不会在这里转死 */
        ticks = 0;
    }
}

app_err_t audio_read_frame(int16_t *buf, size_t cap_samples, size_t *got_samples, uint32_t timeout_ms)
{
    if (buf == NULL || cap_samples < AUDIO_FRAME_SAMPLES) {
        return APP_ERR_INVALID_ARG;
    }
    if (got_samples != NULL) {
        *got_samples = 0;
    }
    if (s_dev == NULL || s_frame_sem == NULL || s_mic_state != AUDIO_MIC_ON) {
        return APP_ERR_INVALID_STATE;
    }

    const app_err_t err = ring_pop(buf, NULL, timeout_ms);
    if (err != APP_OK) {
        return err;
    }
    if (got_samples != NULL) {
        *got_samples = AUDIO_FRAME_SAMPLES;
    }
    return APP_OK;
}

/* ---- 单声道化 ---- */

/**
 * 交织帧的 scratch。放内部 RAM 而不是栈上：调用者是 voice 任务（栈 8192），
 * 而 1280B 的临时缓冲每个任务各准备一份没有意义 —— 同一时刻只有一个读者。
 */
static int16_t s_mono_scratch[APP_AUDIO_FRAME_SAMPLES_2CH];

app_err_t audio_read_frame_mono(int16_t *buf, size_t cap_samples, size_t *got_samples,
                                uint32_t timeout_ms)
{
    if (buf == NULL || cap_samples < APP_AUDIO_MONO_SAMPLES) {
        return APP_ERR_INVALID_ARG;
    }
    if (got_samples != NULL) {
        *got_samples = 0;
    }

    const app_err_t err = ring_pop(s_mono_scratch, NULL, timeout_ms);
    if (err != APP_OK) {
        return err;
    }

    /* 交织顺序：偶数下标 slot0、奇数下标 slot1（见音频头文件里「不能用 1 通道」的实测）。
     * 取哪一路 / 要不要平均，由 audio_pcm.c 一处决定（APP_AUDIO_MONO_SLOT），
     * 这样 voice、控制台、以及以后任何只读单声道的消费者拿到的都是同一份数据。 */
    audio_pcm_downmix(s_mono_scratch, APP_AUDIO_MONO_SAMPLES, (uint8_t)APP_AUDIO_MONO_SLOT, buf);

    if (got_samples != NULL) {
        *got_samples = APP_AUDIO_MONO_SAMPLES;
    }
    return APP_OK;
}

app_err_t audio_read_frame_aec(int16_t *mono, int16_t *ref, size_t cap_samples, size_t *got_samples,
                               uint32_t timeout_ms)
{
    if (mono == NULL || ref == NULL || mono == ref || cap_samples < APP_AUDIO_MONO_SAMPLES) {
        return APP_ERR_INVALID_ARG;
    }
    if (got_samples != NULL) {
        *got_samples = 0;
    }
    if (s_dev == NULL || s_frame_sem == NULL || s_mic_state != AUDIO_MIC_ON) {
        return APP_ERR_INVALID_STATE;
    }

    const app_err_t err = ring_pop(s_mono_scratch, ref, timeout_ms);
    if (err != APP_OK) {
        return err;
    }
    audio_pcm_downmix(s_mono_scratch, APP_AUDIO_MONO_SAMPLES, (uint8_t)APP_AUDIO_MONO_SLOT, mono);
    if (got_samples != NULL) {
        *got_samples = APP_AUDIO_MONO_SAMPLES;
    }
    return APP_OK;
}

/* ---- 多通道自检 ---- */
/* 扫描缓冲用静态：4 通道 × 320 samples × 2B = 2.5KB。放在调用者栈上会顶穿
 * 控制台 REPL 的 5KB 栈（那里还要 printf 格式化）。 */
static int16_t s_scan_buf[APP_AUDIO_MAX_CHANNEL * APP_AUDIO_FRAME_SAMPLES];

app_err_t audio_mic_scan(uint8_t channel, uint32_t duration_ms, uint32_t *rms_out)
{
    if (s_dev == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (channel < 1U || channel > APP_AUDIO_MAX_CHANNEL || rms_out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    /* 自检期间占住采集通路：voice 任务会对齐开麦，不挡住它的话它会在扫描中途
     * 把设备重开成 mono 格式，扫描读到的就是错位数据（旧实现有这个竞态）。 */
    taskENTER_CRITICAL(&s_ctl_mux);
    if (s_scan_busy || s_play_pending) {
        taskEXIT_CRITICAL(&s_ctl_mux);
        return APP_ERR_BUSY;
    }
    s_scan_busy = true;
    taskEXIT_CRITICAL(&s_ctl_mux);

    /* 同一个 data_if 不能有两个读者：先按正常路径关麦（状态机含 40ms 停读 + standby），
     * 否则 esp_codec_dev_open 会与正在进行的 read 打架 */
    const bool was_on = (mic_state_get() == AUDIO_MIC_ON);
    const app_err_t derr = audio_mic_enable(false);
    if (derr != APP_OK) {
        APP_LOGW(TAG, "scan_mic_off_fail", "err=%d", (int)derr);
        taskENTER_CRITICAL(&s_ctl_mux);
        s_scan_busy = false;
        taskEXIT_CRITICAL(&s_ctl_mux);
        return derr;
    }

    esp_codec_dev_sample_info_t fs = {
        .sample_rate     = APP_AUDIO_RATE_HZ,
        .channel         = channel,
        .bits_per_sample = 16,
    };
    esp_err_t err = esp_codec_dev_open(s_dev, &fs);
    if (err != ESP_CODEC_DEV_OK) {
        APP_LOGW(TAG, "scan_open_fail", "ch=%u err=%d", (unsigned)channel, (int)err);
        for (uint8_t c = 0; c < channel; c++) {
            rms_out[c] = 0U;
        }
        taskENTER_CRITICAL(&s_ctl_mux);
        s_scan_busy = false;
        taskEXIT_CRITICAL(&s_ctl_mux);
        if (was_on) {
            const app_err_t rerr = audio_mic_enable(true);
            if (rerr != APP_OK) {
                APP_LOGW(TAG, "restore_fail", "err=%d keep_muted=1", (int)rerr);
            }
        }
        return APP_ERR_CODEC;
    }
    (void)esp_codec_dev_set_in_gain(s_dev, AUDIO_IN_GAIN_DB);

    const size_t frame_samples = (size_t)channel * APP_AUDIO_FRAME_SAMPLES;
    const int    frames = (int)(duration_ms / APP_AUDIO_FRAME_MS);

    uint64_t sumsq[APP_AUDIO_MAX_CHANNEL] = {0};
    uint32_t nsamp = 0;
    int      got = 0;

    for (int i = 0; i < frames; i++) {
        if (esp_codec_dev_read(s_dev, s_scan_buf, frame_samples * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
            continue;
        }
        got++;
        /* 交织数据：第 k 个样本属于第 k % channel 路。这样不需要假设
         * 「先排左声道」还是「先排参考」，只是把每一路的样本归到自己名下 */
        for (size_t k = 0; k < frame_samples; k++) {
            const int32_t v = s_scan_buf[k];
            sumsq[k % channel] += (uint64_t)((int64_t)v * v);
        }
        nsamp++;
    }

    for (uint8_t c = 0; c < channel; c++) {
        rms_out[c] = (nsamp > 0U) ? (uint32_t)sqrtf((float)((double)sumsq[c] / (double)nsamp)) : 0U;
    }

    (void)esp_codec_dev_close(s_dev);
    taskENTER_CRITICAL(&s_ctl_mux);
    s_scan_busy = false;
    taskEXIT_CRITICAL(&s_ctl_mux);
    /* 扫描结束不能把设备留在 4 通道上：恢复业务 mono 格式并重新通知采集任务；
     * 恢复失败就保持静音（宁可没声音，也不要让上游拿到格式不对的音频）。 */
    if (was_on) {
        const app_err_t rerr = audio_mic_enable(true);
        if (rerr != APP_OK) {
            APP_LOGW(TAG, "restore_fail", "err=%d keep_muted=1", (int)rerr);
        }
    }
    return (got > 0) ? APP_OK : APP_ERR_TIMEOUT;
}

/* ---- 播放侧（DAC）：audio_out 任务 + 只读 API ---- */
/* 输出帧缓冲 20ms 立体声（640 samples = 1280B）静态放内部 RAM：实时域禁堆，
 * 也不放在 audio_out 任务栈上（4KB 栈要留给 esp_codec_dev 调用链）。 */
static int16_t s_tx_buf[APP_AUDIO_FRAME_SAMPLES_2CH];
/** AEC 参考帧 scratch：从即将写进 TX 的双声道帧取主 slot，640B 静态放内部 RAM */
static int16_t s_tx_ref[APP_AUDIO_MONO_SAMPLES];

static bool play_expired(uint64_t deadline_us)
{
    return (deadline_us != 0ULL) && ((uint64_t)esp_timer_get_time() >= deadline_us);
}

/**
 * 关 DAC 后重建 ADC 使能状态。
 *
 * `esp_codec_dev_close(s_dac_dev)` 走 es8389_enable(false)：整芯片 mute + PA 低 + bias standby，
 * 它并不知道另一个 BSP 实例（audio_adc）还处于 enabled=true。这里把 ADC 真的关一次再
 * 打开，让 bias/unmute 与软件状态重新一致；采集环不清（见 mic_hw_open_mono(false)）。
 */
static bool mic_restore_after_dac(void)
{
    if (mic_state_get() != AUDIO_MIC_ON) {
        return true; /* 播放期间麦本来就是关的，无需恢复 */
    }
    const esp_err_t cerr = esp_codec_dev_close(s_dev);
    const app_err_t oerr = mic_hw_open_mono(false);
    aec_ref_reset(); /* 播放已结束：旧参考时隙不能再被采到 */
    if (cerr != ESP_CODEC_DEV_OK || oerr != APP_OK) {
        APP_LOGE(TAG, "mic_restore_fail", "close=%d open=%d", (int)cerr, (int)oerr);
        mic_state_set(AUDIO_MIC_OFF);
        return false;
    }
    (void)app_task_notify(APP_TASK_AUDIO_IN);
    APP_LOGI(TAG, "mic_restored", "after=dac_close");
    return true;
}

/** 按 20ms 帧把源数据写进 I2S。返回 APP_OK/APP_ERR_TIMEOUT/APP_ERR_CODEC；被 stop 也返回 OK */
static app_err_t play_stream(audio_play_src_t src, const int16_t *pcm, size_t samples, uint32_t freq_hz,
                             uint64_t deadline_us)
{
    size_t   pos = 0U;
    uint32_t phase = 0U; /* 连续相位累加器：跨帧不断相，拆帧与整段生成逐样本一致 */

    while (pos < samples) {
        if (s_play_stop_req) {
            return APP_OK;
        }
        if (play_expired(deadline_us)) {
            return APP_ERR_TIMEOUT;
        }

        size_t n = samples - pos;
        if (n > APP_AUDIO_FRAME_SAMPLES) {
            n = APP_AUDIO_FRAME_SAMPLES;
        }
        if (src == AUDIO_PLAY_SRC_PCM) {
            (void)audio_pcm_pack_frame_2ch(pcm + pos, n, APP_AUDIO_FRAME_SAMPLES, s_tx_buf);
        } else {
            audio_tone_sine_stereo(s_tx_buf, n, &phase, freq_hz, APP_AUDIO_RATE_HZ);
            if (n < APP_AUDIO_FRAME_SAMPLES) {
                memset(&s_tx_buf[n * APP_AUDIO_CHANNELS], 0,
                       (APP_AUDIO_FRAME_SAMPLES - n) * APP_AUDIO_CHANNELS * sizeof(int16_t));
            }
        }

        /* AEC 同源回采：存的是「这一帧即将写进 TX 的样本」，不是从喇叭旁再采一次。
         * 采样率/帧长/时间基与采集帧一致（16k / 20ms / 绝对时隙），AFE 端按 M/R 交织喂。 */
        audio_pcm_downmix(s_tx_buf, APP_AUDIO_MONO_SAMPLES, (uint8_t)APP_AUDIO_MONO_SLOT0, s_tx_ref);
        aec_ref_put(aec_slot_now(), s_tx_ref);

        /* 写一帧 1280B（20ms）。正常时阻塞在 DMA 上自然按采样率节拍返回；
         * 超时上限 1000ms 是 BSP 的 DEFAULT_WAIT_TIMEOUT，不会无限挂死。 */
        const esp_err_t err = esp_codec_dev_write(s_dac_dev, s_tx_buf, APP_AUDIO_FRAME_BYTES_2CH);
        if (err != ESP_CODEC_DEV_OK) {
            APP_LOGW(TAG, "play_write_fail", "err=%d pos=%u/%u", (int)err, (unsigned)pos,
                     (unsigned)samples);
            return APP_ERR_CODEC;
        }
        pos += n;
        (void)esp_task_wdt_reset();
    }
    return APP_OK;
}

static app_err_t play_run_job(audio_play_src_t src, const int16_t *pcm, size_t samples, uint32_t freq_hz,
                              uint64_t deadline_us)
{
    /* 还没关麦就被叫停/超时：不必碰麦克风，也不用开 PA */
    if (s_play_stop_req) {
        return APP_OK;
    }
    if (play_expired(deadline_us)) {
        return APP_ERR_TIMEOUT;
    }
    /* AEC 全双工：不再关麦。DAC open 只做 bias_on + unmute，与 ADC 已开状态一致；
     * close 时的整芯片 standby 由 mic_restore_after_dac() 统一修复。 */

    esp_codec_dev_sample_info_t fs = {
        .sample_rate     = APP_AUDIO_RATE_HZ,
        .channel         = APP_AUDIO_CHANNELS,
        .bits_per_sample = 16,
    };
    esp_err_t err = esp_codec_dev_open(s_dac_dev, &fs);
    if (err != ESP_CODEC_DEV_OK) {
        APP_LOGW(TAG, "dac_open_fail", "err=%d", (int)err);
        return APP_ERR_CODEC;
    }
    s_play_dac_open = true;

    /* esp_codec_dev 默认音量 0（-96dB）：必须在 open 后显式写一次，否则会「有波形没声音」 */
    err = esp_codec_dev_set_out_vol(s_dac_dev, (int)s_volume_pct);
    if (err != ESP_CODEC_DEV_OK) {
        APP_LOGW(TAG, "dac_vol_fail", "err=%d vol=%u", (int)err, (unsigned)s_volume_pct);
    }
    APP_LOGI(TAG, "play_start", "src=%d samples=%u freq=%u vol=%u", (int)src, (unsigned)samples,
             (unsigned)freq_hz, (unsigned)s_volume_pct);

    app_err_t result = play_stream(src, pcm, samples, freq_hz, deadline_us);

    /* 正常播完补静音把 DMA 队列顶空（见 AUDIO_PLAY_DRAIN_FRAMES）。被 stop / 超时 /
     * 出错时不补：用户要的是立刻静音，爆音风险让位于停止延迟。 */
    if (result == APP_OK && !s_play_stop_req) {
        memset(s_tx_buf, 0, sizeof(s_tx_buf));
        for (unsigned i = 0; i < AUDIO_PLAY_DRAIN_FRAMES; i++) {
            if (s_play_stop_req) {
                break;
            }
            (void)esp_task_wdt_reset();
            if (esp_codec_dev_write(s_dac_dev, s_tx_buf, APP_AUDIO_FRAME_BYTES_2CH) != ESP_CODEC_DEV_OK) {
                result = APP_ERR_CODEC;
                break;
            }
        }
    }

    /* esp_codec_dev_close 不调 es8389_suspend（没有那 500ms 延迟），只走 enable(false)：
     * mute + 拉低 PA + bias standby（70ms）—— 这会让同芯片的 ADC 也静音，所以必须重建。 */
    const esp_err_t cerr = esp_codec_dev_close(s_dac_dev);
    s_play_dac_open = false;
    if (cerr != ESP_CODEC_DEV_OK) {
        APP_LOGW(TAG, "dac_close_fail", "err=%d", (int)cerr);
        if (result == APP_OK) {
            result = APP_ERR_CODEC;
        }
    }
    if (!mic_restore_after_dac() && result == APP_OK) {
        result = APP_ERR_CODEC;
    }
    APP_LOGI(TAG, "play_done", "err=%d", (int)result);
    return result;
}

/** audio_out 任务体（核 1 / prio 21 / 看门狗已由任务表订阅） */
static void audio_out_task(void *arg)
{
    (void)arg;

    for (;;) {
        (void)esp_task_wdt_reset();

        if (!s_play_pending) {
            /* 与 audio_in 同样的通知/空转模式：提交侧 app_task_notify 立刻唤醒，
             * 没人用时 200ms 醒一次喂狗（WDT=10s，裕量充足）。 */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(AUDIO_IDLE_POLL_MS));
            continue;
        }

        audio_play_src_t src = AUDIO_PLAY_SRC_NONE;
        const int16_t   *pcm = NULL;
        size_t           samples = 0U;
        uint32_t         freq = 0U;
        uint64_t         deadline = 0ULL;
        uint32_t         seq = 0U;
        taskENTER_CRITICAL(&s_ctl_mux);
        src      = s_job_src;
        pcm      = s_job_pcm;
        samples  = s_job_samples;
        freq     = s_job_freq_hz;
        deadline = s_job_deadline_us;
        seq      = s_job_seq;
        taskEXIT_CRITICAL(&s_ctl_mux);

        const app_err_t result = play_run_job(src, pcm, samples, freq, deadline);

        /* 收尾顺序很重要：先在锁内写好 done_seq/done_result，再清 pending —— 等待者按
         * 自己的作业序号取结果，即使下一段播放已经提交也不会串号。此时 DAC 已 close、
         * ADC 已由 mic_restore_after_dac() 恢复，两个实例不再同时使能。 */
        taskENTER_CRITICAL(&s_ctl_mux);
        s_job_src      = AUDIO_PLAY_SRC_NONE;
        s_job_pcm      = NULL;
        s_job_samples  = 0U;
        s_job_freq_hz  = 0U;
        s_done_result  = result;
        s_done_seq     = seq;
        s_play_pending = false;
        taskEXIT_CRITICAL(&s_ctl_mux);
    }
}

static app_err_t play_submit(audio_play_src_t src, const int16_t *pcm, size_t samples, uint32_t freq_hz,
                             uint32_t timeout_ms, uint32_t *seq_out)
{
    uint64_t wait_ms;
    if (timeout_ms != 0U) {
        wait_ms = (uint64_t)timeout_ms;
    } else {
        const uint64_t dur_ms = (uint64_t)samples * 1000ULL / (uint64_t)APP_AUDIO_RATE_HZ;
        wait_ms = dur_ms + AUDIO_PLAY_MARGIN_MS;
    }
    const uint64_t deadline_us = (uint64_t)esp_timer_get_time() + wait_ms * 1000ULL;

    taskENTER_CRITICAL(&s_ctl_mux);
    if (s_play_pending || s_scan_busy) {
        taskEXIT_CRITICAL(&s_ctl_mux);
        return APP_ERR_BUSY;
    }
    s_play_pending     = true; /* 立刻占门控：voice 任务下一拍就不会再开麦 */
    s_play_stop_req    = false;
    s_job_seq++;
    if (s_job_seq == 0U) {
        s_job_seq = 1U; /* 0 留给初始状态 */
    }
    *seq_out           = s_job_seq;
    s_job_src          = src;
    s_job_pcm          = pcm;
    s_job_samples      = samples;
    s_job_freq_hz      = freq_hz;
    s_job_deadline_us  = deadline_us;
    taskEXIT_CRITICAL(&s_ctl_mux);

    (void)app_task_notify(APP_TASK_AUDIO_OUT);
    return APP_OK;
}

static app_err_t play_wait(uint32_t my_seq)
{
    for (;;) {
        app_err_t result;
        taskENTER_CRITICAL(&s_ctl_mux);
        const bool done = (s_done_seq == my_seq);
        result = s_done_result;
        taskEXIT_CRITICAL(&s_ctl_mux);
        if (done) {
            return result;
        }
        /* 调用者可能是实时域任务（有 WDT）也可能是控制台（未订阅）。先查状态再
         * reset：对未订阅任务直接 reset 会打印 "task not found" 错误日志，刷屏。 */
        if (esp_task_wdt_status(NULL) == ESP_OK) {
            (void)esp_task_wdt_reset();
        }
        vTaskDelay(pdMS_TO_TICKS(AUDIO_PLAY_POLL_MS));
    }
}

app_err_t audio_play_pcm(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    if (pcm == NULL || samples == 0U || samples > APP_AUDIO_PLAY_MAX_SAMPLES) {
        return APP_ERR_INVALID_ARG;
    }
    if (!s_dac_ready || s_dac_dev == NULL) {
        return APP_ERR_NOT_SUPPORTED;
    }
    uint32_t seq = 0U;
    const app_err_t err = play_submit(AUDIO_PLAY_SRC_PCM, pcm, samples, 0U, timeout_ms, &seq);
    if (err != APP_OK) {
        return err;
    }
    return play_wait(seq);
}

/** 提示音参数的唯一校验口，同步/异步 API 共用，避免两边上限悄悄长歪 */
static app_err_t tone_samples(uint32_t freq_hz, uint32_t duration_ms, size_t *samples)
{
    if (samples == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    *samples = 0U;
    if (freq_hz == 0U || freq_hz > APP_AUDIO_TONE_MAX_HZ) {
        return APP_ERR_INVALID_ARG;
    }
    if (duration_ms == 0U || duration_ms > APP_AUDIO_TONE_MAX_MS) {
        return APP_ERR_INVALID_ARG;
    }
    if (!s_dac_ready || s_dac_dev == NULL) {
        return APP_ERR_NOT_SUPPORTED;
    }
    const size_t n = audio_tone_samples_for_ms(duration_ms, APP_AUDIO_RATE_HZ);
    if (n == 0U) {
        return APP_ERR_INVALID_ARG;
    }
    *samples = n;
    return APP_OK;
}

app_err_t audio_play_tone(uint32_t freq_hz, uint32_t duration_ms, uint32_t timeout_ms)
{
    size_t samples = 0U;
    const app_err_t verr = tone_samples(freq_hz, duration_ms, &samples);
    if (verr != APP_OK) {
        return verr;
    }
    uint32_t seq = 0U;
    const app_err_t err = play_submit(AUDIO_PLAY_SRC_TONE, NULL, samples, freq_hz, timeout_ms, &seq);
    if (err != APP_OK) {
        return err;
    }
    return play_wait(seq);
}

app_err_t audio_play_tone_async(uint32_t freq_hz, uint32_t duration_ms)
{
    size_t samples = 0U;
    const app_err_t verr = tone_samples(freq_hz, duration_ms, &samples);
    if (verr != APP_OK) {
        return verr;
    }
    uint32_t seq = 0U; /* 不等待：提交后本调用就结束，done_seq 有无人取都不影响播放 */
    return play_submit(AUDIO_PLAY_SRC_TONE, NULL, samples, freq_hz, 0U, &seq);
}

app_err_t audio_play_stop(void)
{
    taskENTER_CRITICAL(&s_ctl_mux);
    if (s_play_pending) {
        s_play_stop_req = true;
    }
    taskEXIT_CRITICAL(&s_ctl_mux);
    return APP_OK;
}

bool audio_play_active(void)
{
    return s_play_pending;
}

bool audio_dac_ready(void)
{
    return s_dac_ready;
}

app_err_t audio_set_volume(uint8_t percent)
{
    if (percent > 100U) {
        return APP_ERR_INVALID_ARG;
    }
    /* 先记值：即使此刻 DAC 不可用/没在播，下次播放开头也会按这个值写硬件 */
    s_volume_pct = percent;
    if (!s_dac_ready || s_dac_dev == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (!s_play_dac_open) {
        return APP_OK;
    }
    const esp_err_t err = esp_codec_dev_set_out_vol(s_dac_dev, (int)percent);
    if (err != ESP_CODEC_DEV_OK) {
        APP_LOGW(TAG, "vol_fail", "err=%d vol=%u", (int)err, (unsigned)percent);
        return APP_ERR_CODEC;
    }
    return APP_OK;
}

uint8_t audio_get_volume(void)
{
    return s_volume_pct;
}
