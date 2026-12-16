/**
 * afe_port.c — ESP-SR AFE（AFE_SR）封装：建实例、喂帧、取结果、开关 WakeNet
 *
 * ============================================================================
 * 一、输入格式为什么是 "MR"（2026-12-16 起；此前是 "M"）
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
 * 反汇编确认解析结果：offset 0=total_ch_num、4=mic_num、8=mic_ids、
 * 12=ref_num、16=ref_ids。因此 "MR" → total=2、mic=1（下标 0）、ref=1（下标 1），
 * feed 必须给 2×chunk 个 int16，偶数 M / 奇数 R；1mic 分支保持不变
 * （分支条件是 `pcm_config.mic_num==1`，不是 total_ch_num）。
 *
 * 回采参考来自**正在写进 I2S TX 的那一份 PCM/tone 数据本身**（不是从 ADC 再采一次），
 * 由 app_audio 在 `esp_codec_dev_write()` 前按 20ms 时隙存进参考环，audio_in 任务
 * 取采集帧时按同一时隙取出，voice 侧拼成交织流。无播放时填全零帧，时间基不能断。
 *
 * 千万别写 "MMNR"：`mic_num` 会变 2 → 走 2mic/se 分支，`feed()` 每次读 4×chunk，
 * 而 carry 只准备 2×chunk → 越界读 4KB。这不是「AEC 无效」而是「一喂就踩内存」。
 *
 * ============================================================================
 * 二、AEC 参数与帧长（反汇编结论，别凭感觉改）
 * ============================================================================
 * `esp_afe_sr_1mic.c.obj:afe_init_aec_ns` 在 aec_init=true 时：
 *   1. 把 feed_frame_size（实例 offset 144）先置 -1；
 *   2. `aec_get_chunksize()`（libesp_audio_processor.a:esp_aec.c.obj，返回 handle+4）
 *      得到 AEC 帧长，16kHz 下算得 512；
 *   3. 因 -1 < 512 且 `512 % -1 == 0`，feed_frame_size 被改成 512 ——
 *      **开 AEC 后 `get_feed_chunksize()` 从 160 变 512**，这是本文件所有配比记账、
 *      carry 容量、日志数字的真相来源；
 *   4. `get_fetch_chunksize()` 仍恒为 512，`get_fetch_channel_num()` 恒为 1。
 * 于是 feed:fetch 从 3.2:1 变成 1:1；每次喂 2×512 个交织样本，产物仍是 512 个单声道
 * 样本，`s_pending` 按**每通道**样本记账即可。
 *
 * `aec_filter_length` 表示滤波器覆盖几个 feed chunk（官方 issue #138 的答复）：
 * 16k 下每段 512/16000 = 32ms。默认档 4 段 = 128ms，覆盖 I2S DMA 队列
 * （6×240 帧≈90ms）+ 声波传播时延；真机若发现回声残留/CPU 超预算，用串口
 * `aec profile strong|lite` 切档（重启生效，参数表在 aec_tuning.c），不改本文件。
 * `AEC_MODE_SR_LOW_COST` 是 esp-sr 头文件对 16k 语音识别的推荐档，内存/CPU 都可控。
 * se 仍关闭：本板主麦只有一路有效信号，没有空间信息可做波束成形。
 */#include "afe_port.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "model_path.h"

#include "nvs.h"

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

/** AEC 档位持久化。命名空间与 app_voice 的静音偏好共用，key 不同，互不牵连 */
#define AFE_NVS_NAMESPACE      "voice"
#define AFE_NVS_KEY_AEC_PROFILE "aec_prof"

/** AFE 输入格式，取值理由见文件头第一节。**改这一行等于改喂进来的路数** */
#define AFE_INPUT_FORMAT "MR"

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
static uint32_t                  s_chunk;       /**< get_feed_chunksize()：M=160，MR+AEC=512（每通道样本） */
static uint32_t                  s_fetch_chunk; /**< get_fetch_chunksize()，真机 512 */
static uint32_t                  s_pending;     /**< 已 feed 成功、尚未被 fetch 消费的样本数 */
static bool                      s_wakenet_on;
static aec_profile_t             s_aec_profile = AEC_PROFILE_DEFAULT;
static aec_tuning_t              s_aec_tuning  = { 4U, 1U };

/** 开机读档位：NVS 没有记录 / 值越界都回默认档，绝不把非法值喂给 esp-sr */
static aec_profile_t load_aec_profile(void)
{
    nvs_handle_t h;
    if (nvs_open(AFE_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return AEC_PROFILE_DEFAULT;
    }
    uint8_t v = (uint8_t)AEC_PROFILE_DEFAULT;
    const esp_err_t err = nvs_get_u8(h, AFE_NVS_KEY_AEC_PROFILE, &v);
    nvs_close(h);
    if (err != ESP_OK || (int)v >= (int)AEC_PROFILE_COUNT) {
        return AEC_PROFILE_DEFAULT;
    }
    return (aec_profile_t)v;
}

aec_profile_t afe_port_aec_profile_get(void)
{
    return s_aec_profile;
}

aec_tuning_t afe_port_aec_tuning_get(void)
{
    return s_aec_tuning;
}

app_err_t afe_port_aec_profile_set(aec_profile_t profile)
{
    if ((int)profile < 0 || (int)profile >= (int)AEC_PROFILE_COUNT) {
        return APP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    if (nvs_open(AFE_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return APP_ERR_NOT_SUPPORTED;
    }
    esp_err_t err = nvs_set_u8(h, AFE_NVS_KEY_AEC_PROFILE, (uint8_t)profile);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return (err == ESP_OK) ? APP_OK : APP_ERR_IO;
}

app_err_t afe_port_init(void)
{
    if (s_afe != NULL) {
        return APP_OK;
    }

    s_aec_profile = load_aec_profile();
    if (!aec_tuning_get(s_aec_profile, &s_aec_tuning)) {
        s_aec_profile = AEC_PROFILE_DEFAULT;
        (void)aec_tuning_get(s_aec_profile, &s_aec_tuning);
    }
    APP_LOGI(TAG, "aec_profile", "name=%s filter=%u nlp=%u reboot_applied=1",
             aec_profile_name(s_aec_profile), (unsigned)s_aec_tuning.filter_length,
             (unsigned)s_aec_tuning.nlp_level);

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

    /* ---- 算法开关：aec + ns + vad + wakenet；se 仍关（只有一路有效麦）---- */
    cfg->aec_init         = true; /* 回采参考已接通，见文件头两节 */
    cfg->aec_mode         = AEC_MODE_SR_LOW_COST;
    cfg->aec_filter_length = (int)s_aec_tuning.filter_length;
    cfg->aec_nlp_level    = (aec_nlp_level_t)s_aec_tuning.nlp_level;
    cfg->se_init          = false; /* 单麦没有波束成形可做 */
    cfg->ns_init          = true;  /* 单通道降噪对远场唤醒有实际收益 */
    cfg->vad_init         = true;  /* 起音/判停的唯一人声判据 */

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

    /* ⚠️ `afe_config_check()` 在 total_ch_num!=1 且 agc_mode==AFE_AGC_MODE_WEBRTC(0) 时，
     * 会把 aec_init 直接清零（反汇编 `afe_config_check+0x12..0x144`：先读
     * `agc_mode(+104)`，为 0 且 `aec_init(+0)` 为真 → 日志 → `sb zero,0(s0)`）。
     * 本配置 agc_init=false、agc_mode 默认 0，所以必须在 check **之后**把 AEC 四项
     * 重新钉回 —— 否则 create_from_config 拿到的仍是无 AEC 配置，"MR" 会喂出越界读。
     * 其它冲突项（se/ns/vad）仍由 check 决定，不在这里覆盖。 */
    s_cfg->aec_init          = true;
    s_cfg->aec_mode          = AEC_MODE_SR_LOW_COST;
    s_cfg->aec_filter_length = (int)s_aec_tuning.filter_length;
    s_cfg->aec_nlp_level     = (aec_nlp_level_t)s_aec_tuning.nlp_level;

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

    /* 这一条是给「喂进来的路数」兜底的硬断言：carry 只准备了 2 路交织，
     * 万一 esp-sr 把 "MR" 解析成别的路数，feed 会直接读越界。宁可现在就失败。 */
    const int ch = s_handle->get_feed_channel_num(s_afe);
    if (ch != 2 || s_chunk == 0U || s_fetch_chunk == 0U || s_chunk > APP_VOICE_CARRY_SAMPLES) {
        APP_LOGE(TAG, "feed_shape_bad", "format=%s ch=%d chunk=%u fetch_chunk=%u carry=%u",
                 AFE_INPUT_FORMAT, ch, (unsigned)s_chunk, (unsigned)s_fetch_chunk,
                 (unsigned)APP_VOICE_CARRY_SAMPLES);
        afe_port_deinit();
        return APP_ERR_AFE;
    }

    /* chunk 与 fetch_chunk 一并打印：feed:fetch 配比是判断 AFE 是否会挨饿的第一手证据。
     * aec 参数也进日志：真机若出现「播报时被自己唤醒」，第一件事是核对 filter_len。 */
    APP_LOGI(TAG, "ready",
             "format=%s ch=%d chunk=%u fetch_chunk=%u rate=%d wakenet=%s vad_ns=%d "
             "aec=%d aec_mode=%d aec_len=%d aec_nlp=%d aec_prof=%s se=%d",
             AFE_INPUT_FORMAT, ch, (unsigned)s_chunk, (unsigned)s_fetch_chunk,
             (int)s_handle->get_samp_rate(s_afe), wn_name, (int)(s_cfg->vad_min_noise_ms),
             (int)(s_cfg->aec_init), (int)(s_cfg->aec_mode), (int)(s_cfg->aec_filter_length),
             (int)(s_cfg->aec_nlp_level), aec_profile_name(s_aec_profile), (int)(s_cfg->se_init));
    return APP_OK;
}

bool afe_port_aec_enabled(void)
{
    return (s_afe != NULL && s_cfg != NULL) ? (bool)s_cfg->aec_init : false;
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
     * 长度口径是「每通道 chunk × 2 bytes」：AEC 开启后 chunk=512 → raw 预期 1024。
     * 交织帧本身是 2×chunk 个 int16（4096B），别把两者混为一谈。
     * 原始返回值统一交给纯函数翻译，host 可注入 raw 做契约测试。 */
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

    /* ===== 配比门控（第 7 轮根因修复，AEC 开启后配比随之变化）=====
     * AFE 一次 fetch 消费 fetch_chunk(512) 个样本；一次 feed 写 chunk 个样本
     * （"M" 时 160 → 3.2:1，"MR"+AEC 时 512 → 1:1）。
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
