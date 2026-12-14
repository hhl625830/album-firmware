/**
 * telemetry.c — 60s 遥测摘要任务
 *
 * 每 60s 汇总一组「实时性 + 稳定性」指标：
 *   - 栈水位：app_task_stack_report()（打印全部任务剩余，返回最小剩余字节）
 *   - 堆碎片：内部 RAM / PSRAM 剩余（长期下降 = 泄漏或碎片化）
 *   - 事件总线：队列深度 / 累计丢弃（丢弃 = 控制面背压，丢的是状态变化不是数据）
 *   - 音频流水线：环缓冲水位（读端跟不上会涨满，即 EV_AUDIO_OVERFLOW 的温床）
 *   - 期限看门狗：违规 / 迟到 / 早到 / 降级态（TWDT 抓不到的「迟到的帧」）
 *
 * 为什么 60s 而不是 10s：这些指标是慢变量，10s 一次只会刷屏不增量。60s 也正好是
 * 云端遥测的常规上送节拍。为什么允许丢一拍：遥测不是主链，丢了下一拍补上即可。
 *
 * 分层：本组件是「汇总消费方」，只依赖各域的只读快照接口，反向无依赖（app_audio /
 * app_core 都不依赖本组件），不引入环。
 */
#include "telemetry.h"

#include "app_audio.h"
#include "app_core.h"

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "telemetry";

#define TELEMETRY_PERIOD_MS 60000U

static void telemetry_task(void *arg)
{
    (void)arg;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TELEMETRY_PERIOD_MS));

        /* 打印全部任务栈水位，返回剩余最少那个任务的剩余字节（§4.2 栈预算下限的
         * 运行期证据，长期低于阈值就是栈即将顶穿的前兆） */
        const size_t min_stack_free = app_task_stack_report();

        uint32_t violations = 0U, late = 0U, early = 0U;
        bool     degraded = false;
        audio_deadline_stats(&violations, &late, &early, &degraded);

        /* 事件总线的两类新增观测：慢订阅者（谁在拖 prio15）与丢弃分类（丢的是哪一类）。
         * 都是只读快照，遥测是慢变量，读到的不是同一拍一致快照也不影响趋势判断。 */
        uint32_t slow_calls = 0U, slow_max_us = 0U, slow_max_id = 0U;
        app_event_slow_stats(&slow_calls, &slow_max_us, &slow_max_id);
        uint32_t drop_cat[7] = { 0U };
        app_event_dropped_by_cat(drop_cat);

        /* 内部 RAM 拆成三个数分开看，别只报总量：S31 手记第十篇的 OOM 是
         * 「总量看着还有、连续块不够」——WiFi 十个静态 RX buffer 各要 1.7KB
         * 连续内部 RAM，总量 24~28KB 时照样分不出来。我们语音卡在「差 32KB」
         * 也属这类，只有 largest 能说清差在总量还是差在 fragmentation。
         *   total   → 还有没有
         *   min     → 峰值扛不扛得住（长期下降 = 泄漏）
         *   largest → 这一次分配成不成 */
        APP_LOGI(TAG, "snapshot",
                 "min_stack=%u heap_int=%u heap_int_min=%u heap_int_largest=%u heap_psram=%u "
                 "evt_depth=%u evt_drop=%u drop_voice=%u drop_photo=%u drop_net=%u "
                 "drop_pair=%u drop_wifi=%u drop_ui=%u drop_other=%u "
                 "slow_calls=%u slow_max_us=%u slow_max_id=%u "
                 "ring=%u dl_viol=%u dl_late=%u dl_early=%u dl_degraded=%d",
                 (unsigned)min_stack_free,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)app_event_queue_depth(),
                 (unsigned)app_event_dropped_count(),
                 (unsigned)drop_cat[0], (unsigned)drop_cat[1], (unsigned)drop_cat[2],
                 (unsigned)drop_cat[3], (unsigned)drop_cat[4], (unsigned)drop_cat[5],
                 (unsigned)drop_cat[6],
                 (unsigned)slow_calls, (unsigned)slow_max_us, (unsigned)slow_max_id,
                 (unsigned)audio_ring_depth(),
                 (unsigned)violations, (unsigned)late, (unsigned)early, (int)degraded);
    }
}

app_err_t telemetry_start(void)
{
    const app_err_t err = app_task_create(APP_TASK_TELEMETRY, telemetry_task, NULL);
    if (err != APP_OK) {
        APP_LOGW(TAG, "task_fail", "err=%d", (int)err);
        return err;
    }
    APP_LOGI(TAG, "started", "period_ms=%u", (unsigned)TELEMETRY_PERIOD_MS);
    return APP_OK;
}
