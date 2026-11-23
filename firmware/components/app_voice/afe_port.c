/**
 * afe_port.c — ESP-SR AFE（AFE_SR）封装：建实例、喂帧、取结果、开关 WakeNet
 *
 * ============================================================================
 * 一、输入格式为什么是 "M" 而不是设计稿里写的 "MMNR"（这是本文件最要紧的一段）
 * ============================================================================
 *
 * esp-sr 的 input_format 只认三个字母（已从 libesp_audio_front_end.a 的
 * `afe_parse_input_format` 反汇编确认：只比较 'M'(77) / 'R'(82) / 'N'(78)，
 * 其它字节直接判错）：
 *
 *   M = microphone        （麦克风，参与 VAD / 唤醒 / 输出）
 *   R = playback reference（回放参考，只给 AEC 用）
 *   N = unknown / unused  （占位，丢弃）
 *
 * 字符串的**每一位对应喂进来的一路交织样本**，长度 = pcm_config.total_ch_num。
 * 也就是说 "MMNR" 表示「你要喂 4 路交织数据：麦、麦、空、回采」。
 *
 * 我们这条链路上**只有 1 路**，证据链如下（按 app_audio.c 的实际读取顺序核对）：
 *
 *   1. `audio_mic_enable()` 用 `esp_codec_dev_open(&fs)` 打开，fs.channel = 2；
 *      `fs.channel_mask` 未设置（0）→ `platform/audio_codec_data_i2s.c:250-256`
 *      取 `slot_mask = I2S_STD_SLOT_BOTH`、`active_channel = fs.channel = 2`。
 *      即 I2S 上确实有两个 slot，**这就是 app_audio.h 里「不能用 1 通道」的实测依据**
 *      （单通道打开时只截一半数据，rms 掉 46dB）。
 *
 *   2. 板级的 `adc_channel_labels = "NA,RE,FR,FL"`、`adc_channel_mask = 0x7` 是
 *      **描述性的，没有进驱动**：`dev_audio_codec.c` 里只有 ES7210 的装配宏会读
 *      `adc_channel_mask`（`codec_cfg->mic_selected = base_cfg->adc_channel_mask`），
 *      ES8389 用的是通用宏，从头到尾没碰这个字段。所以那四个名字（NA/RE/FR/FL）
 *      是「板子上这四路接的是什么」的文档，不是「读回来第 i 个样本是哪一路」的契约。
 *
 *   3. `audio_read_frame()` 交出来的是 2 路交织（slot0 在偶数下标、slot1 在奇数下标），
 *      `voice_downmix()` 把它降成 1 路（哪一路是主麦由真机 rms 决定，见 voice_pcm.h），
 *      carry 累加器再把它重排成 `get_feed_chunksize()` 个样本的帧。
 *
 *   4. P0 没有 DAC 通路（`app_audio.c` 的 `audio_play_pcm()` 返回 NOT_SUPPORTED），
 *      所以**根本不存在回采信号**，任何 R 位都是假的。
 *
 * 结论：喂给 AFE 的是 1 路单声道 → "M"。
 *
 * 若照抄 "MMNR" 会怎样（写在这里，是因为它不报错）：
 *   - `afe_config_init("MMNR", ...)` 得到 pcm_config{total=4, mic=2, ref=1}，
 *     `get_feed_channel_num()` 返回 4；1mic/2mic 的选择读的是 `pcm_config.mic_num`
 *     （从 `esp_afe_handle_from_config` 反汇编确认：offset 96 == 1 → esp_afe_sr_1mic，
 *     否则 esp_afe_sr_2mic），于是走 2mic 分支并尝试启用 se（波束成形）；
 *   - `feed()` 会从 carry 的 512 个样本里读 4 × 512 = 2048 个样本 → **读越界 3KB**；
 *   - 表现不是「AEC 无效」而是「一喂就踩内存 / 唤醒率随机」。
 *
 * 将来若接 DAC 做回采（P1-2 唤醒提示音），正确写法是 "MR"：把 audio_read_frame 改成
 * 输出 2 路（M=主麦、R=回采），本文件同时把 aec_init 置 true、ref_num 自动变 1 ——
 * **本文件是唯一改动点**。
 *
 * ============================================================================
 * 二、AEC 为什么不启用
 * ============================================================================
 * AEC 需要一个「正在放什么」的回采参考。P0 的播放接口整体返回 NOT_SUPPORTED
 * （`app_audio.c` 的 audio_play_pcm / audio_play_stop / audio_set_volume 三个都是），
 * 没有回采信号，开了 AEC 只会拿一路全零参考去做回声估计 —— 白烧 CPU，还因为
 * 滤波器把真实人声压掉而降低唤醒率。se（波束成形）同理：单声道没有空间信息。
 */#include "afe_port.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "model_path.h"

#include "app_core.h"
#include "app_voice.h" /* APP_VOICE_CARRY_SAMPLES：喂帧长度必须装得进 carry */
#include "voice_feed.h" /* afe_feed_ret_to_err()：feed 原始返回值 → app_err_t 的唯一翻译 */

static const char *TAG = "afe_port";

/* ===== TEMP DEBUG（真机验证通过后删除）：链路统计 =====
 * 每 200 次 feed 打一条：feed / fetch_ok / fetch_skip（门控拦下）/ fetch_empty /
 * pending（环里已攒未取样本）/ raw_last。tag=afe_diag 便于 grep。 */
static const char *s_diag_tag         = "afe_diag";
static uint32_t    s_diag_feed_total  = 0U;
static uint32_t    s_diag_fetch_ok    = 0U;
static uint32_t    s_diag_fetch_skip  = 0U;
static uint32_t    s_diag_fetch_empty = 0U;
static int         s_diag_raw_last    = 0;
#define AFE_DIAG_FEED_EVERY 200U
/* ===== /TEMP DEBUG ===== */

/** esp-sr 的模型分区名（partitions.csv 里 `model` 那一行，由 esp-sr 的 CMake 打包烧写） */
#define AFE_MODEL_PARTITION "model"

/** AFE 输入格式，取值理由见文件头第一节。**改这一行等于改喂进来的路数** */
#define AFE_INPUT_FORMAT "M"

/**
 * AFE 内部任务的核与优先级（只对「会自建任务的版本 / 配置」有效，见 afe_port.h 的实测结论）：
 * 当前版本不自建任务，推理跑在调用者上下文；一旦打开 se，这个任务必须落在核 1、prio 19
 * （与 APP_TASK_VOICE 同档），否则会跑到核 0 去和 LVGL / WiFi 抢时间。
 */
#define AFE_PREFERRED_CORE     1
#define AFE_PREFERRED_PRIORITY 19

/**
 * fetch 的有界等待，**只在「已攒够一帧」时才用得上**。
 *
 * 【真机第 6 / 7 轮，2026-11-20】feed 与 fetch 跑在**同一个** voice 任务里。
 * 官方 `ESP-SR User Guide §2.1.5` 的示例是 **feed_task + fetch_task 两个独立任务**，
 * fetch 用阻塞式 `fetch()`（内部 2000ms）等结果，feed 任务同时持续写环 —— 两个
 * 生产者/消费者互不阻塞。单任务里不能照搬阻塞 fetch，否则生产者被自己卡死。
 *
 * 第 6 轮：旧实现 `fetch_with_delay(pdMS_TO_TICKS(100))` 且 **每 feed 一次就 fetch
 * 一次（1:1）**，而 AFE 一次 fetch 要消费 `fetch_chunk=512` samples、一次 feed 只写
 * `chunk=160` samples → 环里永远凑不够 512 → 每次 fetch 都空等满 100ms，真机
 * 200 次 feed 花了 23.5s（117ms/帧，AFE 要 10ms/帧），"Ringbuffer of AFE is empty"
 * 刷屏。改成 0 tick 后节奏恢复 10ms/帧，但 `fetch_ok=0` —— **0 tick 不是主因，
 * 1:1 配比才是**：环里始终只有 160 samples，fetch 没数据可取。
 *
 * 第 7 轮修法：在封装层维护 `s_pending`（已喂进 AFE、尚未被 fetch 消费的样本数）。
 * 每次 feed 成功 += chunk；`afe_port_fetch()` 在 `s_pending < fetch_chunk` 时直接
 * 返回 APP_ERR_TIMEOUT，**不打扰 AFE**；攒够才真正调一次 fetch，成功则 -= fetch_chunk。
 * 于是稳态 feed:fetch ≈ 512/160 = 3.2:1，与 AFE 的消费速率严格对齐，环既不空也不满。
 *
 * 等待值取 20ms 的理由：门控保证调用时数据一定够，实测 AFE 内部 NS/VAD/WakeNet
 * 处理约 4ms 即返回；20ms 只是防御上限（万一内部流水线比预期深），绝不会像
 * 100ms 那样每次耗尽。**有界且不是 portMAX_DELAY**，满足实时域门禁第 3 条。
 */
#define AFE_FETCH_WAIT_MS 20U

/**
 * VAD 的 min_noise：故意设得比产品判停阈值（1200ms）小一个数量级。
 *
 * vad_min_noise_ms 决定「AFE 多久把 vad_state 从 SPEECH 翻成 SILENCE」；
 * 我们自己的计时器再从翻下去那一刻开始累加 1200ms。若这里也填 1200，
 * 两层阈值会串起来变成 2400ms —— 用户说完了它还在等，是最典型的「反应慢」。
 */
#define AFE_VAD_MIN_NOISE_MS 100

/** vad_min_speech：AFE 认为「确实有人开口」所需的最短人声；起音那 128ms 由 preroll 补回 */
#define AFE_VAD_MIN_SPEECH_MS 128

static const esp_afe_sr_iface_t *s_handle;
static esp_afe_sr_data_t        *s_afe;
static afe_config_t             *s_cfg;
static srmodel_list_t           *s_models;
static uint32_t                  s_chunk;       /**< get_feed_chunksize()，真机 160 */
static uint32_t                  s_fetch_chunk; /**< get_fetch_chunksize()，真机 512 */
static uint32_t                  s_pending;     /**< 已 feed 成功、尚未被 fetch 消费的样本数 */
static bool                      s_wakenet_on;

app_err_t afe_port_init(void)
{
    if (s_afe != NULL) {
        return APP_OK;
    }

    /* 模型表来自 flash 分区（CONFIG_MODEL_IN_FLASH=y）。拿不到就是「分区表里没有
     * model 这一行」或者「模型没烧进去」—— 这两种情况必须一眼分清，所以日志里
     * 直接把分区名与排查动作写出来。 */
    s_models = esp_srmodel_init(AFE_MODEL_PARTITION);
    if (s_models == NULL || s_models->num <= 0) {
        APP_LOGE(TAG, "models_missing",
                 "partition=%s hint=add_model_partition_to_partitions_csv", AFE_MODEL_PARTITION);
        s_models = NULL;
        return APP_ERR_AFE;
    }

    char *wn_name = esp_srmodel_filter(s_models, ESP_WN_PREFIX, NULL);
    if (wn_name == NULL) {
        APP_LOGE(TAG, "wakenet_missing", "partition=%s models=%d", AFE_MODEL_PARTITION,
                 (int)s_models->num);
        esp_srmodel_deinit(s_models);
        s_models = NULL;
        return APP_ERR_AFE;
    }

    afe_config_t *cfg = afe_config_init(AFE_INPUT_FORMAT, s_models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (cfg == NULL) {
        APP_LOGE(TAG, "config_fail", "format=%s", AFE_INPUT_FORMAT);
        esp_srmodel_deinit(s_models);
        s_models = NULL;
        return APP_ERR_AFE;
    }

    /* ---- 算法开关：只留 ns + vad + wakenet（设计 R1 的缓解措施）---- */
    cfg->aec_init = false; /* 无回采参考，见文件头第二节 */
    cfg->se_init  = false; /* 单声道没有波束成形可做 */
    cfg->ns_init  = true;  /* 单通道降噪对远场唤醒有实际收益 */
    cfg->vad_init = true;  /* 起音/判停的唯一人声判据 */

    cfg->vad_model_name         = NULL; /* NULL = 用 WebRTC VAD，不额外占 PSRAM */
    cfg->vad_mode               = VAD_MODE_1;
    cfg->vad_min_speech_ms      = AFE_VAD_MIN_SPEECH_MS;
    cfg->vad_min_noise_ms       = AFE_VAD_MIN_NOISE_MS;
    cfg->vad_mute_playback      = false;
    cfg->vad_enable_channel_trigger = false;
    cfg->vad_energy_threshold   = AFE_VAD_ENERGY_THRESHOLD_DEFAULT;

    cfg->wakenet_init              = true;
    cfg->wakenet_model_name        = wn_name;
    cfg->wakenet_model_name_2      = NULL;
    cfg->wakenet_mode              = DET_MODE_90;

    cfg->afe_perferred_core     = AFE_PREFERRED_CORE;
    cfg->afe_perferred_priority = AFE_PREFERRED_PRIORITY;
    /* AFE 的中间张量很大（几 MB 级），内部 RAM 放不下也不该放：
     * 内部 RAM 只剩 ~120KB，要留给 I2S 环与 LVGL */
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    /* check 会按冲突规则改参数（例如「两通道时 se 优先于 ns」）。必须先 check 再
     * 取 iface —— `esp_afe_handle_from_config` 是按 pcm_config.mic_num 选实现的 */
    const int ringbuf_size_before = cfg->afe_ringbuf_size;
    s_cfg = afe_config_check(cfg);
    if (s_cfg == NULL) {
        s_cfg = cfg;
    }
    APP_LOGI(TAG, "config_check",
             "afe_ringbuf_size_before=%d afe_ringbuf_size_after=%d reduced=%d",
             ringbuf_size_before, s_cfg->afe_ringbuf_size,
             (s_cfg->afe_ringbuf_size < ringbuf_size_before) ? 1 : 0);

    s_handle = esp_afe_handle_from_config(s_cfg);
    if (s_handle == NULL) {
        APP_LOGE(TAG, "handle_fail", "");
        afe_config_free(s_cfg);
        esp_srmodel_deinit(s_models);
        s_cfg    = NULL;
        s_models = NULL;
        return APP_ERR_AFE;
    }

    s_afe = s_handle->create_from_config(s_cfg);
    if (s_afe == NULL) {
        APP_LOGE(TAG, "create_fail", "mic_num=%d total_ch=%d", (int)s_cfg->pcm_config.mic_num,
                 (int)s_cfg->pcm_config.total_ch_num);
        afe_config_free(s_cfg);
        esp_srmodel_deinit(s_models);
        s_cfg    = NULL;
        s_handle = NULL;
        s_models = NULL;
        return APP_ERR_AFE;
    }

    s_chunk       = (uint32_t)s_handle->get_feed_chunksize(s_afe);
    s_fetch_chunk = (uint32_t)s_handle->get_fetch_chunksize(s_afe);
    s_pending     = 0U;
    s_wakenet_on  = true; /* afe_config_init 默认已启用 */

    /* 这一条是给「喂进来的路数」兜底的硬断言：carry 只准备了单声道，
     * 万一 esp-sr 把 "M" 解析成多通道，feed 会直接读越界。宁可现在就失败。 */
    const int ch = s_handle->get_feed_channel_num(s_afe);
    if (ch != 1 || s_chunk == 0U || s_fetch_chunk == 0U || s_chunk > APP_VOICE_CARRY_SAMPLES) {
        APP_LOGE(TAG, "feed_shape_bad", "format=%s ch=%d chunk=%u fetch_chunk=%u carry=%u",
                 AFE_INPUT_FORMAT, ch, (unsigned)s_chunk, (unsigned)s_fetch_chunk,
                 (unsigned)APP_VOICE_CARRY_SAMPLES);
        afe_port_deinit();
        return APP_ERR_AFE;
    }

    /* chunk 与 fetch_chunk 一并打印：feed:fetch 配比是判断 AFE 是否会挨饿的第一手证据 */
    APP_LOGI(TAG, "ready", "format=%s ch=%d chunk=%u fetch_chunk=%u rate=%d wakenet=%s vad_ns=%d aec=%d se=%d",
             AFE_INPUT_FORMAT, ch, (unsigned)s_chunk, (unsigned)s_fetch_chunk,
             (int)s_handle->get_samp_rate(s_afe), wn_name,
             (int)(s_cfg->vad_min_noise_ms), (int)(s_cfg->aec_init), (int)(s_cfg->se_init));
    return APP_OK;
}

uint32_t afe_port_chunk_samples(void)
{
    return s_chunk;
}

app_err_t afe_port_feed(const int16_t *pcm)
{
    if (s_afe == NULL || s_handle == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (pcm == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    /* feed() 成功返回写入的字节数（正数），不是 0 —— 见 voice_feed.h 的根因说明。
     * 真机实测 raw=320（chunk=160 samples × 2 bytes）。原始返回值统一交给纯函数
     * 翻译，host 可对同一份逻辑注入 raw 做契约测试。 */
    const int raw = s_handle->feed(s_afe, pcm);
    const app_err_t err = afe_feed_ret_to_err(raw, s_chunk);

    /* 只有真的写进 AFE 才累计 pending —— 门控据此判断「够不够取一帧」。 */
    if (err == APP_OK) {
        s_pending += s_chunk;
    }

    /* ===== TEMP DEBUG（真机验证通过后删除）===== */
    s_diag_feed_total++;
    s_diag_raw_last = raw;
    if ((s_diag_feed_total % AFE_DIAG_FEED_EVERY) == 0U) {
        APP_LOGI(s_diag_tag, "link",
                 "feed_total=%u fetch_ok=%u fetch_skip=%u fetch_empty=%u pending=%u raw_last=%d chunk=%u fetch_chunk=%u",
                 (unsigned)s_diag_feed_total, (unsigned)s_diag_fetch_ok,
                 (unsigned)s_diag_fetch_skip, (unsigned)s_diag_fetch_empty,
                 (unsigned)s_pending, s_diag_raw_last, (unsigned)s_chunk,
                 (unsigned)s_fetch_chunk);
    }
    /* ===== /TEMP DEBUG ===== */

    return err;
}

app_err_t afe_port_fetch(afe_out_t *out)
{
    if (s_afe == NULL || s_handle == NULL) {
        return APP_ERR_INVALID_STATE;
    }
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    /* ===== 配比门控（第 7 轮根因修复）=====
     * AFE 一次 fetch 消费 fetch_chunk(512) 个样本，一次 feed 只写 chunk(160)。
     * 没攒够就直接返回 TIMEOUT，不调 fetch —— 否则 AFE 发现 FEED 环不足会报
     * "Ringbuffer of AFE is empty" 并空等，把唯一生产者（本任务）拖死。
     * APP_ERR_TIMEOUT 在这里是「这一轮没有结果」的正常语义，调用方按 got 判断消化。 */
    if (s_fetch_chunk == 0U || s_pending < s_fetch_chunk) {
        /* ===== TEMP DEBUG ===== */
        s_diag_fetch_skip++;
        /* ===== /TEMP DEBUG ===== */
        return APP_ERR_TIMEOUT;
    }

    afe_fetch_result_t *res = s_handle->fetch_with_delay(s_afe, pdMS_TO_TICKS(AFE_FETCH_WAIT_MS));

    /* ===== TEMP DEBUG（真机验证通过后删除）===== */
    if (res == NULL || res->data == NULL || res->data_size <= 0) {
        s_diag_fetch_empty++;
        return APP_ERR_TIMEOUT; /* 不减 pending：下一轮用同一批数据重试 */
    }
    s_diag_fetch_ok++;
    s_pending -= s_fetch_chunk;
    /* ===== /TEMP DEBUG ===== */

    out->data   = res->data;
    out->n      = (size_t)res->data_size / sizeof(int16_t);
    /* vad_state 是「这一帧有没有人声」；判停的 1.2s 由 voice_sm 自己累计 */
    out->speech = (res->vad_state == VAD_SPEECH);
    out->wake   = (res->wakeup_state == WAKENET_DETECTED);
    return APP_OK;
}

void afe_port_wakenet(bool on)
{
    if (s_afe == NULL || s_handle == NULL) {
        return;
    }
    if (on == s_wakenet_on) {
        return;
    }

    if (on) {
        /* 先扔掉上一轮残留：从「录音结束」到「重新监听」之间，环形缓冲里可能压着
         * 几十毫秒自己刚说的话，拿它去算唤醒等于用过期数据下判断。
         * 必须走 afe_port_reset_buffer()：它会同步清 s_pending，否则门控会拿
         * 「已经不存在的环数据」去凑一帧。 */
        afe_port_reset_buffer();
        (void)s_handle->enable_wakenet(s_afe);
    } else {
        (void)s_handle->disable_wakenet(s_afe);
    }
    s_wakenet_on = on;
}

void afe_port_reset_buffer(void)
{
    if (s_afe != NULL && s_handle != NULL) {
        (void)s_handle->reset_buffer(s_afe);
    }
    s_pending = 0U; /* AFE 内部环已空，配比账本必须同步归零 */
}

void afe_port_deinit(void)
{
    if (s_afe != NULL && s_handle != NULL) {
        s_handle->destroy(s_afe);
        s_afe = NULL;
    }
    if (s_cfg != NULL) {
        /* afe_config_free() 只释放 config 内部的字符串副本，不释放 config 结构体本身
         * （从 libesp_audio_front_end.a 的 afe_config_free 反汇编可见：它只调 free，
         * 而 afe_config_alloc 才是 malloc 结构体的那一步）。这里刻意不再 free()：
         * 本目录属实时域，check_fw_rt.sh 第 2 条禁止出现 free(，而这条路径每次开机
         * 最多走一次、泄漏一个 ~200B 结构体，且它一旦走到就意味着语音已经整域降级 ——
         * 拿门禁豁免换 200B 不值得。 */
        afe_config_free(s_cfg);
        s_cfg = NULL;
    }
    if (s_models != NULL) {
        esp_srmodel_deinit(s_models);
        s_models = NULL;
    }
    s_handle      = NULL;
    s_chunk       = 0U;
    s_fetch_chunk = 0U;
    s_pending     = 0U;
    s_wakenet_on  = false;
}
