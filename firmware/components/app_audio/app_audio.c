/**
 * app_audio.c — ES8389 采集通路（BSP audio_adc 设备 + esp_codec_dev）
 *
 * 为什么录音要独立任务：I2S 是硬实时（20ms 一帧），错过一期就丢帧。voice 那边
 * 要做 AFE / 唤醒 / 上传，任何一次阻塞都会把音频撕出空洞。所以 audio_in 独占
 * `esp_codec_dev_read()`，把帧推进 16 帧环形缓冲；所有消费者只读环，不碰 I2S。
 *
 * 为什么默认不 open codec：产品契约是「上电静音、唤醒前音频不出端」。
 * `esp_codec_dev_close()` 之后 ES8389 的 ADC 通路是真的关掉了；只在软件里丢帧
 * 不算关麦 —— 那只是不上传，麦克风仍在工作。
 *
 * 为什么用 BSP 的 audio_adc 而不是自己配 I2S：MCLK 未接线（GPIO2 未接）、slot
 * 宽度与通道掩码都固化在板级描述里（adc_channel_mask="0111"，RE/FR/FL）。自己抄
 * 一份引脚与时钟参数，换板或 BSP 升版时两处会给出不同答案，且没有任何地方会报错。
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
 * 而唤醒延迟由 app_task_notify 兜底 —— 开麦那一侧置完 s_mic_on 会立刻通知本任务，
 * 不靠轮询发现，所以拉长空转周期不会吃掉用户说话的头几个字。
 * WDT=10s，200ms 一次 reset 留足余量；开麦后仍走 20ms 帧节拍，不受此值影响。 */
#define AUDIO_IDLE_POLL_MS 200U

static esp_codec_dev_handle_t s_dev;
static bool                   s_mic_on;
static SemaphoreHandle_t      s_frame_sem;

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
static uint32_t     s_head;
static uint32_t     s_count;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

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
}

/** 推一帧进环。满了丢最旧的一帧（读端跟不上是读端的问题，不能把整环倒掉） */
static bool ring_push(const int16_t *frame)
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

        if (!s_mic_on) {
            /* 计数型任务通知：被 app_task_notify 唤醒时立刻返回，无人通知则最多
             * 睡 AUDIO_IDLE_POLL_MS。醒来先喂狗（循环顶已喂），再复查 s_mic_on。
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

        if (ring_push(frame)) {
            /* 溢出是「读端太慢」的唯一直接证据，只在发生的那一帧报一次 */
            app_event_t ev = { .id = EV_AUDIO_OVERFLOW, .len = sizeof(int32_t) };
            ev.p.i32 = (int32_t)APP_AUDIO_RING_FRAMES;
            (void)app_event_post(&ev);
        }
    }
}

/* V1.3 T04：VOL± 物理键经 EV_KEY_ACTION 调音量。步进只改一个静态字节，
 * 不分配、不加锁 —— app_audio 属实时域，check_fw_rt.sh 会拦下堆分配与 mutex。 */
static uint8_t s_key_volume_pct = 100U;

static void on_key_action(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_KEY_ACTION || ev->len < 2U) {
        return;
    }
    uint8_t want = s_key_volume_pct;
    if (ev->p.raw[0] == (uint8_t)APP_KEY_VOL_UP) {
        const unsigned v = (unsigned)s_key_volume_pct + APP_KEY_VOL_STEP_PCT;
        want = (v > 100U) ? 100U : (uint8_t)v;
    } else if (ev->p.raw[0] == (uint8_t)APP_KEY_VOL_DOWN) {
        want = (s_key_volume_pct < APP_KEY_VOL_STEP_PCT)
                   ? 0U : (uint8_t)(s_key_volume_pct - APP_KEY_VOL_STEP_PCT);
    } else {
        return; /* MODE / SET 不属于音量 */
    }
    s_key_volume_pct = want;
    (void)audio_set_volume(s_key_volume_pct);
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

    APP_LOGI(TAG, "ready", "rate=%u ch=%u frame_bytes=%u ring=%u gain_db=%d",
             (unsigned)APP_AUDIO_RATE_HZ, (unsigned)APP_AUDIO_CHANNELS, (unsigned)APP_AUDIO_FRAME_BYTES_2CH,
             (unsigned)APP_AUDIO_RING_FRAMES, AUDIO_IN_GAIN_DB);
    return APP_OK;
}

app_err_t audio_mic_enable(bool enable)
{
    if (s_dev == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (enable == s_mic_on) {
        return APP_OK;
    }

    if (enable) {
        /* 16k / 单声道 / 16bit：与 AFE 输入格式一致。esp_codec_dev 会把 BSP 里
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
        ring_reset();
        /* 开麦重新起振：重同步期限看门狗，避免把「停读这段时间」算进下一次节拍 */
        audio_deadline_resync(&s_deadline);
        s_deadline_degraded = false;
        s_mic_on = true;
        /* 唤醒空转中的采集任务：本函数在调用方任务里跑，audio_in 可能正睡在
         * 200ms 通知等待里。不通知就要等它自然醒来，丢掉用户说话的开头。 */
        (void)app_task_notify(APP_TASK_AUDIO_IN);
        APP_LOGI(TAG, "mic_on", "rate=%u ch=%u bits=16", (unsigned)APP_AUDIO_RATE_HZ,
                 (unsigned)APP_AUDIO_CHANNELS);
        return APP_OK;
    }

    /* 先停读再关 codec：反过来会让正在 read 的任务拿到「codec 已关闭」的错误，
     * 那条错误与真掉帧在日志里分不开 */
    s_mic_on = false;
    vTaskDelay(pdMS_TO_TICKS(APP_AUDIO_FRAME_MS * 2U));
    ring_reset();
    const esp_err_t err = esp_codec_dev_close(s_dev);
    APP_LOGI(TAG, "mic_off", "err=%d", (int)err);
    return APP_OK;
}

bool audio_mic_enabled(void)
{
    return s_mic_on;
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

app_err_t audio_read_frame(int16_t *buf, size_t cap_samples, size_t *got_samples, uint32_t timeout_ms)
{
    if (buf == NULL || cap_samples < AUDIO_FRAME_SAMPLES) {
        return APP_ERR_INVALID_ARG;
    }
    if (got_samples != NULL) {
        *got_samples = 0;
    }
    if (s_dev == NULL || s_frame_sem == NULL || !s_mic_on) {
        return APP_ERR_INVALID_STATE;
    }

    TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        if (xSemaphoreTake(s_frame_sem, ticks) != pdPASS) {
            return APP_ERR_TIMEOUT;
        }

        bool ok = false;
        taskENTER_CRITICAL(&s_mux);
        if (s_count > 0U) {
            memcpy(buf, s_ring[s_head], APP_AUDIO_FRAME_BYTES_2CH);
            s_head = (s_head + 1U) % APP_AUDIO_RING_FRAMES;
            s_count--;
            ok = true;
        }
        taskEXIT_CRITICAL(&s_mux);

        if (ok) {
            if (got_samples != NULL) {
                *got_samples = AUDIO_FRAME_SAMPLES;
            }
            return APP_OK;
        }
        /* 计数信号量与环可能不同步（关麦时被 ring_reset 清过）：继续等，
         * 但不再给新的超时 —— 下一次空转就直接超时返回，不会在这里转死 */
        ticks = 0;
    }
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

    size_t got2 = 0;
    const app_err_t err =
        audio_read_frame(s_mono_scratch, APP_AUDIO_FRAME_SAMPLES_2CH, &got2, timeout_ms);
    if (err != APP_OK) {
        return err;
    }
    if (got2 < APP_AUDIO_FRAME_SAMPLES_2CH) {
        return APP_ERR_INVALID_STATE;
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

/* ---- 多通道自检 ---- */
/* 扫描缓冲用静态：4 通道 × 320 samples × 2B = 2.5KB。放在调用者栈上会顶穿
 * 控制台 REPL 的 5KB 栈（那里还要 printf 格式化）。 */
static int16_t s_scan_buf[APP_AUDIO_MAX_CHANNEL * APP_AUDIO_FRAME_SAMPLES];

/**
 * 把 codec 恢复到业务格式（mono）。
 *
 * 扫描是人的一次动作，结束后不能顺手把设备留在 4 通道上 —— 那时 voice 若开麦，
 * 每一帧的声道数都是错的，而错误表现是「有声音但识别不了」，最难归因。
 * 恢复失败就保持静音：宁可没声音，也不要让上游拿到格式不对的音频。
 */
static void mic_restore_mono(bool reopen)
{
    s_mic_on = false;
    if (!reopen) {
        return;
    }

    esp_codec_dev_sample_info_t mono = {
        .sample_rate     = APP_AUDIO_RATE_HZ,
        .channel         = APP_AUDIO_CHANNELS,
        .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(s_dev, &mono) == ESP_CODEC_DEV_OK) {
        (void)esp_codec_dev_set_in_gain(s_dev, AUDIO_IN_GAIN_DB);
        ring_reset();
        audio_deadline_resync(&s_deadline);
        s_deadline_degraded = false;
        s_mic_on = true;
        /* 扫描结束恢复采集：同样要立刻唤醒，否则下一个 20ms 帧要等空转醒来做 */
        (void)app_task_notify(APP_TASK_AUDIO_IN);
    } else {
        APP_LOGW(TAG, "restore_fail", "keep_muted=1");
    }
}

app_err_t audio_mic_scan(uint8_t channel, uint32_t duration_ms, uint32_t *rms_out)
{
    if (s_dev == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (channel < 1U || channel > APP_AUDIO_MAX_CHANNEL || rms_out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    /* 同一个 data_if 不能有两个读者：先让采集任务停下（它看 s_mic_on），
     * 再关掉当前 codec，否则 esp_codec_dev_open 会与正在进行的 read 打架 */
    const bool was_on = s_mic_on;
    s_mic_on = false;
    vTaskDelay(pdMS_TO_TICKS(APP_AUDIO_FRAME_MS * 2U));
    (void)esp_codec_dev_close(s_dev);
    ring_reset();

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
        mic_restore_mono(was_on);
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
    mic_restore_mono(was_on);
    return (got > 0) ? APP_OK : APP_ERR_TIMEOUT;
}

/* ---- 播放侧：DAC 通路尚未接线（M1 只做「找回照片并上屏」） ---- */

app_err_t audio_play_pcm(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    (void)pcm;
    (void)samples;
    (void)timeout_ms;
    return APP_ERR_NOT_SUPPORTED;
}

app_err_t audio_play_stop(void)
{
    return APP_ERR_NOT_SUPPORTED;
}

app_err_t audio_set_volume(uint8_t percent)
{
    (void)percent;
    return APP_ERR_NOT_SUPPORTED;
}
