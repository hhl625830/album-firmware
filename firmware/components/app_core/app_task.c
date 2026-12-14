/**
 * app_task.c — 固件任务表实现（技术方案 §4.2.2）
 *
 * 表是不可变的：所有核/优先级/栈的争议都在这张表里解决，代码里不再出现魔数。
 * 优先级选择的依据只有一条 —— 谁错过期限会被人看见。音频错过 20ms 会断音，排最高；
 * OTA 错过一秒钟没人知道，排最低，好让它被任何前台工作自然抢占。
 */
#include "app_task.h"

#include <inttypes.h>
#include <string.h>

#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_log.h"

static const char *TAG = "app_core";

/* ---------------------------------------------------------------------------
 * 冻结任务表。调整任何一列必须先改 docs/电子相册技术方案.md §4.2.2，
 * 并在 HIL 上复测对应期限；纯代码里改数值 = 绕过评审。
 *
 * 列：id, name, core, prio, stack_bytes, wdt, realtime, deadline
 *
 * display 行仍是 wdt=true：实时域的这条约束不该为了接线而放宽。区别只在于
 * 「谁来 add」——app_task_create 的订阅路径管不到 esp_lvgl_port 建的 taskLVGL，
 * 所以由 display 的 ui_timer_cb 在首次回调（已在 LVGL 任务上下文）里自己 add。
 *
 * ---------------------------------------------------------------------------
 * 为什么 AFE 不放 audio_in（v1.1 语音链路 §〇 问题 1）
 *
 * 曾有两个理由支持「把 AFE 塞进 audio_in」：省一个任务、省一次跨任务交接。
 * 两个都不成立：
 *
 *   1. 优先级不对。audio_in 是 prio 22 —— 与 esp_timer **同优先级**。
 *      AFE 一次 feed+fetch 在 S3 档芯片上是 6~9ms，与 esp_timer 同优先级意味着
 *      LVGL tick、语音链路自己的计时器会被一起推后；而 audio_in 的硬期限是
 *      「20ms 帧节拍 ±2ms」，让它再扛 8ms 推理，两者互相拖垮。
 *      voice 排 prio 19（audio_out 21 之后、display 18 之前）：低于所有 I/O 喂数
 *      的节拍源，高于渲染 —— 丢一帧渲染没人看得见，丢一帧音频是断音。
 *   2. 计数不可归因。合成一个任务后，「I2S 读慢了」与「AFE 卡了」都会体现为同一个
 *      audio_overflow 计数，日志里再也分不出是驱动问题还是推理问题。分成两个任务后，
 *      audio_in 的环缓冲写失败 = I2S 侧，voice 的 carry 溢出 = AFE 侧，各归各的。
 *
 * 交接方式是「audio_in 读 mono 帧 → 计数信号量 → voice 任务带超时等待」，
 * 不是队列拷贝：环缓冲只有一份，voice 侧 320→512 的 carry 累加器就地读，
 * 零额外拷贝、零额外内存（§2.2）。
 * ------------------------------------------------------------------------- */
static const app_task_desc_t s_tasks[APP_TASK_MAX] = {
    { APP_TASK_AUDIO_IN,   "audio_in",   1, 22,  8192, true,  true,  "20ms 帧节拍 ±2ms" },
    { APP_TASK_AUDIO_OUT,  "audio_out",  1, 21,  4096, true,  true,  "20ms 播放帧" },
    /* voice：prio 19 夹在 audio_out(21) 与 display(18) 之间。栈 8KB —— AFE 内部
     * 的 nsnet 推理要占 2~3KB、carry/预录是静态区不进栈，8KB 留给 pcm 拷贝与
     * 上行组包（WAV 头就地写，不额外拷 320KB）。见文件头「为什么 AFE 不放 audio_in」。 */
    { APP_TASK_VOICE,      "voice",      1, 19,  8192, true,  true,  "AFE 帧 32ms 内完成推理（含 8ms 计算）" },
    { APP_TASK_DISPLAY,    "display",    1, 18,  8192, true,  true,  "33ms 一帧（30fps）" },
    { APP_TASK_EVT,        "app_event",  1, 15,  4096, true,  true,  "事件入队到处理 ≤5ms" },
    { APP_TASK_NET,        "net_http",   0,  8, 12288, false, false, "HTTP 8s 超时" },
    { APP_TASK_MQTT,       "mqtt",       0,  7,  8192, false, false, "命令 ack ≤300ms" },
    { APP_TASK_STORAGE,    "storage",    0,  6,  6144, false, false, "SD 4K 随机 ≥300 IOPS" },
    { APP_TASK_PHOTO,      "photo",      0,  5, 12288, false, false, "命令→落盘 P95 ≤1.5s" },
    /* 配对优先级 4：用户正站在设备前等结果，比 telemetry 急；但它只发一次 HTTP，
     * 且一旦绑定成功就退出，不该压过 photo 的命令链。栈 4KB 够放那 192B 请求体与
     * 两个 40/80B 凭据缓冲。 */
    { APP_TASK_PAIR,       "pair",       0,  4,  4096, false, false, "输入→配对结果 ≤1 次往返" },
    { APP_TASK_TELEMETRY,  "telemetry",  0,  3,  4096, false, false, "60s 周期，允许丢一拍" },
    { APP_TASK_OTA,        "ota",        0,  2,  8192, false, false, "无期限（后台）" },
    /* 只创建一次：on_pair_bound() 收到 EV_PAIR_BOUND 后延时 2s 重启回收 BLE 栈。
     * 栈 2048 是这条一次性任务的最小可用值；低优先级 1 保证它不抢 ota 之外任何前台工作。 */
    { APP_TASK_PAIR_REBOOT,"pair_reboot",0,  1,  2048, false, false, "绑定回执后 2s 内重启" },
};

static TaskHandle_t s_handles[APP_TASK_MAX];
static uint8_t      s_created;
/* 只保护「检查句柄 → 发通知」这一段：一次性任务自删除后必须先把句柄清掉，
 * 否则后来者拿着已释放的 TCB 调 xTaskNotifyGive。 */
static portMUX_TYPE s_handle_lock = portMUX_INITIALIZER_UNLOCKED;

const app_task_desc_t *app_task_desc(app_task_id_t id)
{
    if ((int)id < 0 || id >= APP_TASK_MAX) {
        return NULL;
    }
    return &s_tasks[id];
}

app_err_t app_task_check_table(void)
{
    uint8_t i;
    uint8_t prev_rt_prio = 0xFF; /* 实时域优先级必须严格递减 */
    uint8_t prev_bg_prio = 0xFF; /* 非实时域同样递减，保证同一核内语义一致 */

    for (i = 0; i < (uint8_t)APP_TASK_MAX; i++) {
        const app_task_desc_t *d = &s_tasks[i];

        if (d->id != (app_task_id_t)i) {
            APP_LOGE(TAG, "task_table_bad_id", "index=%u id=%d", (unsigned)i, (int)d->id);
            return APP_ERR_INVALID_STATE;
        }
        if (d->name == NULL || d->stack_bytes < 2048) {
            APP_LOGE(TAG, "task_table_bad_row", "id=%d stack=%u", (int)d->id, (unsigned)d->stack_bytes);
            return APP_ERR_INVALID_STATE;
        }
        if (d->core > 1) {
            APP_LOGE(TAG, "task_table_bad_core", "id=%d core=%u", (int)d->id, (unsigned)d->core);
            return APP_ERR_INVALID_STATE;
        }
        /* 实时域的唯一判据：核 1 + 订阅看门狗。二者缺一都意味着「卡住了没人发现」 */
        if (d->realtime != (d->core == 1) || d->realtime != d->wdt) {
            APP_LOGE(TAG, "task_table_rt_mismatch", "id=%d core=%u rt=%d wdt=%d",
                     (int)d->id, (unsigned)d->core, (int)d->realtime, (int)d->wdt);
            return APP_ERR_INVALID_STATE;
        }
        if (d->realtime) {
            if (d->prio >= prev_rt_prio) {
                APP_LOGE(TAG, "task_table_prio_order", "id=%d prio=%u", (int)d->id, (unsigned)d->prio);
                return APP_ERR_INVALID_STATE;
            }
            prev_rt_prio = d->prio;
        } else {
            if (d->prio >= prev_bg_prio) {
                APP_LOGE(TAG, "task_table_prio_order", "id=%d prio=%u", (int)d->id, (unsigned)d->prio);
                return APP_ERR_INVALID_STATE;
            }
            prev_bg_prio = d->prio;
        }
    }

    APP_LOGI(TAG, "task_table_ok", "count=%d rt=5 bg=8", (int)APP_TASK_MAX);
    return APP_OK;
}

app_err_t app_task_create(app_task_id_t id, app_task_fn_t fn, void *arg)
{
    const app_task_desc_t *d = app_task_desc(id);
    if (d == NULL || fn == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    if (s_handles[id] != NULL) {
        APP_LOGW(TAG, "task_dup", "name=%s", d->name);
        return APP_ERR_INVALID_STATE;
    }

    /* ESP-IDF 的 usStackDepth 单位是字节（不是字），不要再乘 sizeof(StackType_t) */
    if (xTaskCreatePinnedToCore((TaskFunction_t)fn, d->name, (uint32_t)d->stack_bytes,
                                arg, (UBaseType_t)d->prio, &s_handles[id], (BaseType_t)d->core) != pdPASS) {
        s_handles[id] = NULL;
        APP_LOGE(TAG, "task_fail", "name=%s stack=%u core=%u",
                 d->name, (unsigned)d->stack_bytes, (unsigned)d->core);
        return APP_ERR_NO_MEM;
    }
    s_created++;

    /* 订阅必须在任务体内首次喂狗前完成，否则首个 10s 窗口内可能被误判 */
    if (d->wdt) {
        const esp_err_t err = esp_task_wdt_add(s_handles[id]);
        if (err != ESP_OK) {
            APP_LOGW(TAG, "wdt_add_fail", "name=%s err=%d", d->name, (int)err);
        }
    }

    APP_LOGI(TAG, "task_start", "name=%s core=%u prio=%u stack=%u deadline=%s",
             d->name, (unsigned)d->core, (unsigned)d->prio,
             (unsigned)d->stack_bytes, d->deadline);
    return APP_OK;
}

app_err_t app_task_wdt_self_join(void)
{
    /* 重复 add 返回 ESP_ERR_INVALID_STATE：调用方（端口任务）可能每帧都会走到这里，
     * 把「已经订阅过」当成成功，免得每次都打一条告警 */
    const esp_err_t err = esp_task_wdt_add(NULL);
    if (err == ESP_ERR_INVALID_STATE) {
        return APP_OK;
    }
    if (err != ESP_OK) {
        APP_LOGW(TAG, "wdt_join_fail", "err=%d", (int)err);
        return APP_ERR_INVALID_STATE;
    }
    return APP_OK;
}

/* eTaskGetState 的字符串化：只有状态名进日志，不改任何调度行为。
 * S31 手记第九篇的判读纪律——低优先级任务被饿死时它是静默的，光看栈水位
 * 「没下降」会误判成还活着；态位才能区分 eReady（就绪却没轮到，= 饥饿）
 * 与 eBlocked（在 socket/通知上合法等待）。连续两拍 eReady 才是饿死信号，
 * 单拍 eReady 只是采样瞬间，别急着归因。 */
static const char *task_state_name(eTaskState st)
{
    switch (st) {
    case eRunning:   return "RUN";
    case eReady:     return "READY";
    case eBlocked:   return "BLOCK";
    case eSuspended: return "SUSPEND";
    case eDeleted:   return "DELETED";
    default:         return "INVALID";
    }
}

size_t app_task_stack_report(void)
{
    size_t min_free = SIZE_MAX;
    uint8_t i;

    for (i = 0; i < (uint8_t)APP_TASK_MAX; i++) {
        if (s_handles[i] == NULL) {
            continue;
        }
        /* 单位换算：uxTaskGetStackHighWaterMark 返回剩余「字」，×4 得字节（RV32） */
        const size_t free_bytes =
            (size_t)uxTaskGetStackHighWaterMark(s_handles[i]) * sizeof(StackType_t);
        if (free_bytes < min_free) {
            min_free = free_bytes;
        }
        APP_LOGI(TAG, "stack_water", "name=%s free=%u total=%u state=%s",
                 s_tasks[i].name, (unsigned)free_bytes, (unsigned)s_tasks[i].stack_bytes,
                 task_state_name(eTaskGetState(s_handles[i])));
    }
    return (min_free == SIZE_MAX) ? 0U : min_free;
}

uint8_t app_task_created_count(void)
{
    return s_created;
}

/* 连续 READY 计数：只在 app_task_starve_scan 的单线程上下文写，无需加锁。
 * eReady = 任务想吃 CPU 却没轮到 = 饥饿；eBlocked = 在队列/通知上合法等待。
 * 单拍 READY 只是采样瞬间的假象（另一个任务恰好正在这个核上跑），连续两拍
 * 才是信号 —— 与 task_state_name 上方的判读纪律一致。 */
static uint8_t s_ready_streak[APP_TASK_MAX];

uint8_t app_task_starve_scan(void)
{
    uint8_t flagged = 0U;
    for (uint8_t i = 0; i < (uint8_t)APP_TASK_MAX; i++) {
        if (s_handles[i] == NULL) {
            s_ready_streak[i] = 0U;
            continue;
        }
        if (eTaskGetState(s_handles[i]) == eReady) {
            if (s_ready_streak[i] < UINT8_MAX) {
                s_ready_streak[i]++;
            }
            /* 只在恰好第 2 拍报一次：第 3 拍及以后不再重复刷屏；
             * 恢复为 BLOCK/RUN 后计数清零，下一轮饥饿会重新报。 */
            if (s_ready_streak[i] == 2U) {
                APP_LOGW(TAG, "task_starve", "name=%s streak=2 hint=ready_not_blocked",
                         s_tasks[i].name);
                flagged++;
            }
        } else {
            s_ready_streak[i] = 0U;
        }
    }
    return flagged;
}

void app_task_mark_deleted(app_task_id_t id)
{
    if ((int)id < 0 || id >= APP_TASK_MAX) {
        return;
    }
    taskENTER_CRITICAL(&s_handle_lock);
    s_handles[id] = NULL;
    taskEXIT_CRITICAL(&s_handle_lock);
}

app_err_t app_task_notify(app_task_id_t id)
{
    if ((int)id < 0 || id >= APP_TASK_MAX) {
        return APP_ERR_INVALID_STATE;
    }
    /* 判空与通知必须在同一临界区：配对学生任务可能正好在另一核对本任务
     * 调 mark_deleted + vTaskDelete，分开写会让通知打在已释放的 TCB 上。 */
    taskENTER_CRITICAL(&s_handle_lock);
    const TaskHandle_t h = s_handles[id];
    if (h == NULL) {
        taskEXIT_CRITICAL(&s_handle_lock);
        return APP_ERR_INVALID_STATE;
    }
    /* 用计数型通知（不是事件组）：呼叫方只关心「有事，快起来看一眼」，
     * 重复呼叫合并成一次也正确 —— 被唤醒者总会重新问一遍世界。 */
    xTaskNotifyGive(h);
    taskEXIT_CRITICAL(&s_handle_lock);
    return APP_OK;
}

