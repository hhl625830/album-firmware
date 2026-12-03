/**
 * app_pair.c — 配对任务（技术方案 §4.6 / 开发文档 §2.2）
 *
 * 分工：
 *   pair_flow.c   纯逻辑：能不能按、能不能发、失败算什么（host 上 99 条断言）
 *   keypad.c      纯逻辑：键在哪儿、点到哪个
 *   本文件         把两者接起来：收按键 → 驱动状态机 → 发 claim → 报事件
 *
 * 为什么必须有一个独立任务：`net_claim()` 是一次最长 15s 的 HTTPS 往返。
 * 放在事件分发任务里会把整条总线堵死（音频的 EV_AUDIO_OVERFLOW 都会卡在队尾）；
 * 放在触摸回调里会让手指抬起后界面冻住。所以按键只走事件（`EV_PAIR_KEY`），
 * 真正的请求在这个任务里跑。
 *
 * 配对成功后任务自杀：设备一辈子只配对一两次，留着 4KB 栈和一个空转循环没有意义。
 */
#include "app_net.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_core.h"
#include "keypad.h"
#include "pair_flow.h"

static const char *TAG = "app_pair";

static pair_flow_t s_flow;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile int8_t s_key = -1; /* -1 = 无按键；否则 0~9 / KP_KEY_DEL */

/**
 * BLE 写进来的整串码（EV_PAIR_CODE）。与按键分开存：
 * 按键是"编辑动作"，这里是"一次给全"，混在一个槽里会让「触屏按了 2 位、
 * 手机又写来 6 位」变成不可推理的中间态。
 * 单槽够用：手机只会在一次配对里写一次码。
 */
static char s_ble_code[PAIR_CODE_LEN + 1];
static bool s_have_ble_code;

/**
 * A08 扫码通道：/provision 随 Wi-Fi 凭据一起送来的 6 位 claim_code。
 * 与 BLE 整串码**分开存**：两者可能先后到达，混一个槽会让「扫码码被键盘按键覆盖」
 * 变成一次不可解释的配对失败。消费时与 BLE 走完全相同的 pair_flow_set_code()
 * → net_claim() 路径，失败后输入仍在，用户可直接降级手输（Wi-Fi 已配好，不丢）。
 */
static char s_claim_code[PAIR_CODE_LEN + 1];
static bool s_have_claim_code;

/* 提交闸门：传输失败后不要立刻重试。
 *
 * 真机实测（没配网）：输满 6 位 → claim 立即返回 -203 → on_result 把状态退回可提交、
 * 输入保留 → 下一轮循环又满足条件 → 再失败，5ms 一轮的死循环，CPU0 被这个 prio4
 * 任务占住。pair_flow 里「网络失败不计数」是对的（不惩罚用户），但**不计数 ≠ 立即重试**：
 * 节奏是任务的事，状态机不管调度。这里 2s 起、翻倍、封顶 30s；键盘全程可编辑，
 * 用户删一位重输不会等这个闸门。 */
static uint32_t s_retry_at_ms;
static uint32_t s_retry_delay_ms;

/** 上一次看到的配网状态：翻转时才知道该把键盘页放出来还是收回去 */
static bool s_wifi_seen;

/** 把当前状态播报给界面。一条事件带全 state/len/result + 已输入字符 ——
 * 分开发会因到达顺序不同拼错界面 */
static void post_progress(void)
{
    /* 没有 Wi-Fi 凭据时**一个字都不发**：屏上就不该出现键盘页。
     *
     * 真机实测过的坑：新机开机停在配对页，手机给的 6 位码敲进去 → claim 连不上
     * 后端 → 屏上「网络不通，请重试」。用户唯一的结论是"这机器连不上网"，
     * 而真正该做的是先配网 —— 那一步的引导（EV_NET_PROV_NEEDED，带热点名）
     * 早就在开机时发过了，只是被这条配对进度顶掉了。
     *
     * 所以顺序反过来：未配网 → 让引导页占屏（配网比输码更前置）；配网成功
     * （s_has_wifi 翻转）后由任务循环补发一次，键盘页这时才出现。
     * 上层（app_ui_model）的 set_scene 为配对页留的独占闸门也同步放宽到配网页。 */
    if (!net_has_wifi()) {
        return;
    }

    uint8_t st;
    uint8_t len;
    uint8_t rs;
    char    code[PAIR_CODE_LEN + 1];

    taskENTER_CRITICAL(&s_lock);
    st = s_flow.state;
    len = s_flow.len;
    rs = s_flow.last_result;
    /* 码字符一起拷：渲染层要逐格显示数字，只能靠这条事件带过去 */
    memcpy(code, s_flow.code, sizeof(code));
    taskEXIT_CRITICAL(&s_lock);

    if (len > PAIR_CODE_LEN) {
        len = PAIR_CODE_LEN;
    }

    app_event_t ev = {0};
    ev.id = EV_PAIR_PROGRESS;
    ev.len = (uint16_t)(3 + len);
    ev.p.raw[0] = st;
    ev.p.raw[1] = len;
    ev.p.raw[2] = rs;
    for (uint8_t i = 0; i < len; i++) {
        ev.p.raw[3 + i] = (uint8_t)code[i];
    }
    (void)app_event_post(&ev);
}

static void on_key(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_PAIR_KEY) {
        return;
    }
    /* 只记最后一次按键：用户在 15s 内连按 6 位，中间的被覆盖会不会丢码？
     * 会 —— 所以按键按下时若已有待处理键，先不覆盖，让任务先消费。
     * 实际节奏是「一次 HTTP 之外每 200ms 读一次」+ notify 立刻唤醒，
     * 手指不可能快过这一轮。真要极限连按，丢的那一位用户看得见（格子没填），
     * 再按一次即可 —— 比在这里排队（需要额外队列与内存）代价小。 */
    __atomic_store_n(&s_key, (int8_t)ev->p.raw[0], __ATOMIC_RELEASE);
    (void)app_task_notify(APP_TASK_PAIR);
}

/** BLE 通道：手机把 6 位码一次写全（EV_PAIR_CODE）。 */
static void on_code(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_PAIR_CODE || ev->len < PAIR_CODE_LEN) {
        return;
    }
    taskENTER_CRITICAL(&s_lock);
    memcpy(s_ble_code, ev->p.raw, PAIR_CODE_LEN);
    s_ble_code[PAIR_CODE_LEN] = '\0';
    s_have_ble_code = true;
    taskEXIT_CRITICAL(&s_lock);
    (void)app_task_notify(APP_TASK_PAIR);
}

/** SoftAP /provision 收到 claim_code（EV_NET_CLAIM_CODE，raw = 6 位 ASCII）。 */
static void on_claim_code(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL || ev->id != EV_NET_CLAIM_CODE || ev->len < PAIR_CODE_LEN) {
        return;
    }
    taskENTER_CRITICAL(&s_lock);
    memcpy(s_claim_code, ev->p.raw, PAIR_CODE_LEN);
    s_claim_code[PAIR_CODE_LEN] = '\0';
    s_have_claim_code = true;
    taskEXIT_CRITICAL(&s_lock);
    (void)app_task_notify(APP_TASK_PAIR);
}

static void pair_task(void *arg)
{
    (void)arg;

    taskENTER_CRITICAL(&s_lock);
    pair_flow_init(&s_flow);
    taskEXIT_CRITICAL(&s_lock);

    s_wifi_seen = net_has_wifi();
    /* 未配对 → 屏幕直接进配对场景，不必等第一次按键；
     * 但没配网时 post_progress 会自己吞掉这条（见函数内注释），屏上留配网引导 */
    post_progress();
    APP_LOGI(TAG, "task_ready", "has_wifi=%d", (int)s_wifi_seen);

    for (;;) {
        const uint32_t now = app_core_uptime_ms();

        /* ---- 0. 配网状态翻转：键盘页的存在与否完全由它决定 ---- */
        const bool has_wifi = net_has_wifi();
        if (has_wifi != s_wifi_seen) {
            s_wifi_seen = has_wifi;
            if (has_wifi) {
                APP_LOGI(TAG, "wifi_ready", "stage=show_keypad");
                post_progress(); /* 配网完成：现在提交才有意义 */
            } else {
                /* 凭据被清（解绑 / 换网）：把屏退回配网引导。热点名由后续的
                 * net_provision_start 补发，这里只需表达"需要配网" */
                APP_LOGW(TAG, "wifi_gone", "stage=hide_keypad");
                app_event_t ev = {0};
                ev.id = EV_NET_PROV_NEEDED;
                (void)app_event_post(&ev);
            }
        }

        /* ---- 1. 消费按键 ---- */
        const int8_t k = __atomic_exchange_n(&s_key, -1, __ATOMIC_ACQ_REL);
        if (k >= 0) {
            bool changed;
            taskENTER_CRITICAL(&s_lock);
            const uint8_t len0 = s_flow.len;
            const uint8_t st0 = s_flow.state;
            if (keypad_is_digit((uint8_t)k)) {
                /* 返回值是「刚好输满」，不用它判断是否重画：
                 * 输满前每一位也要画出来 */
                (void)pair_flow_digit(&s_flow, (char)('0' + (char)k), now);
            } else if ((uint8_t)k == KP_KEY_DEL) {
                (void)pair_flow_backspace(&s_flow, now);
            }
            changed = (s_flow.len != len0) || (s_flow.state != st0);
            const bool incomplete = (s_flow.len < PAIR_CODE_LEN);
            taskEXIT_CRITICAL(&s_lock);
            if (incomplete) {
                /* 用户改了码：退避闸门作废。他要试的是**另一个**码，
                 * 压着不让发只会让人以为按键没生效 */
                s_retry_at_ms    = 0U;
                s_retry_delay_ms = 0U;
            }
            if (changed) {
                post_progress();
            }
        }

        /* ---- 1b. 消费 BLE 写来的整串码 ---- */
        if (__atomic_load_n(&s_have_ble_code, __ATOMIC_ACQUIRE)) {
            char code[PAIR_CODE_LEN + 1];
            taskENTER_CRITICAL(&s_lock);
            memcpy(code, s_ble_code, sizeof(code));
            s_have_ble_code = false;
            const bool ok = pair_flow_set_code(&s_flow, code, now);
            taskEXIT_CRITICAL(&s_lock);

            /* 与触屏输满同一条后续路径：只要进了 READY，下面第 3 段就会自动提交。
             * 手机侧不需要额外"确认配对"的动作 —— 写码就等于按下了最后一位。 */
            APP_LOGI(TAG, "ble_code", "ok=%d", (int)ok);
            if (ok) {
                s_retry_at_ms    = 0U;
                s_retry_delay_ms = 0U;
                post_progress();
            }
        }

        /* ---- 1c. 消费扫码送来的 claim_code ----
         * 与 BLE 整串码同一入口、同一后续提交路径；不直接调 net_claim()，
         * 于是「先执行后 ack / 失败保留输入 / 冷却闸门」都由 pair_flow 统一持有。 */
        if (__atomic_load_n(&s_have_claim_code, __ATOMIC_ACQUIRE)) {
            char code[PAIR_CODE_LEN + 1];
            taskENTER_CRITICAL(&s_lock);
            memcpy(code, s_claim_code, sizeof(code));
            s_have_claim_code = false;
            const bool ok = pair_flow_set_code(&s_flow, code, now);
            taskEXIT_CRITICAL(&s_lock);

            APP_LOGI(TAG, "scan_code", "ok=%d", (int)ok);
            if (ok) {
                s_retry_at_ms    = 0U;
                s_retry_delay_ms = 0U;
                post_progress();
            }
        }

        /* ---- 2. 时间驱动：锁定到期 / 在途超时 / 空闲清空 ---- */
        bool ticked;
        taskENTER_CRITICAL(&s_lock);
        ticked = pair_flow_tick(&s_flow, now);
        taskEXIT_CRITICAL(&s_lock);
        if (ticked) {
            post_progress();
        }

        /* ---- 3. 提交（输满自动，没有确认键） ---- */
        char code[PAIR_CODE_LEN + 1];
        code[0] = '\0';
        bool submit = false;

        taskENTER_CRITICAL(&s_lock);
        uint32_t        wait_ms = 0;
        if (now >= s_retry_at_ms &&
            pair_flow_can_submit(&s_flow, now, &wait_ms) == PAIR_SUBMIT_OK) {
            const char *c = pair_flow_code(&s_flow);
            if (c != NULL && c[0] != '\0') {
                snprintf(code, sizeof(code), "%s", c);
                /* 必须在发请求之前置 CLAIMING：否则这 15s 里用户还能改输入，
                 * 而回来的结果对应的是改之前的码 */
                pair_flow_mark_claiming(&s_flow, now);
                submit = true;
            }
        }
        taskEXIT_CRITICAL(&s_lock);

        if (!submit) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
            continue;
        }

        post_progress(); /* 屏幕显示「正在配对」，用户知道按键已收下 */

        pair_result_t res = PAIR_RESULT_NET;
        (void)net_claim(code, NULL, &res); /* 不重试：节奏由 pair_flow 决定 */

        const uint32_t done_ms = app_core_uptime_ms();
        taskENTER_CRITICAL(&s_lock);
        pair_flow_on_result(&s_flow, res, done_ms);
        taskEXIT_CRITICAL(&s_lock);
        post_progress();

        if (res == PAIR_RESULT_OK) {
            app_event_t ev = {0};
            ev.id = EV_PAIR_BOUND;
            (void)app_event_post(&ev);

            /* 自删除前必须断掉两条入边：不退订的话，重启前的 2s 窗口里按键或
             * BLE 重发码仍会进 on_key/on_code → app_task_notify(PAIR)，
             * 而任务表里的句柄指向已释放的 TCB。先退订，再清句柄，最后才删。 */
            (void)app_event_unsubscribe(EV_PAIR_KEY, on_key);
            (void)app_event_unsubscribe(EV_PAIR_CODE, on_code);
            (void)app_event_unsubscribe(EV_NET_CLAIM_CODE, on_claim_code);
            app_task_mark_deleted(APP_TASK_PAIR);
            APP_LOGI(TAG, "bound", "task=self_delete");
            vTaskDelete(NULL); /* 不返回 */
        }

        /* 传输失败退避；其它结果（码错/过期/在别处被认领）由 pair_flow 自己计数，
         * 不需要额外的闸门 —— 那些是要用户重新输入的，压着反而像卡了。 */
        if (res == PAIR_RESULT_NET) {
            s_retry_delay_ms = (s_retry_delay_ms == 0U) ? 2000U : (s_retry_delay_ms * 2U);
            if (s_retry_delay_ms > 30000U) {
                s_retry_delay_ms = 30000U;
            }
            s_retry_at_ms = done_ms + s_retry_delay_ms;
            APP_LOGW(TAG, "claim_backoff", "wait_ms=%u", (unsigned)s_retry_delay_ms);
        } else {
            s_retry_delay_ms = 0U;
            s_retry_at_ms = 0U;
        }
    }
}

app_err_t net_pair_start(void)
{
    /* 幂等：app_main 的 stage 会调一次，网络恢复后也可能再调一次 ——
     * 重复订阅 + 重复建任务会让同一次按键被两个任务各消费一半，码永远输不满。 */
    static bool s_started;
    if (s_started) {
        return APP_OK;
    }

    /* 已配对：不起任务，也不进配对场景（否则开机就盖住待机界面） */
    if (net_is_paired()) {
        APP_LOGI(TAG, "skip", "reason=already_paired");
        s_started = true;
        return APP_OK;
    }

    const app_err_t err = app_event_subscribe(EV_PAIR_KEY, on_key, NULL);
    if (err != APP_OK) {
        APP_LOGE(TAG, "subscribe_fail", "err=%d", (int)err);
        return err;
    }
    if (app_event_subscribe(EV_PAIR_CODE, on_code, NULL) != APP_OK) {
        APP_LOGE(TAG, "subscribe_fail", "event=pair_code");
        return APP_ERR_IO;
    }
    if (app_event_subscribe(EV_NET_CLAIM_CODE, on_claim_code, NULL) != APP_OK) {
        APP_LOGE(TAG, "subscribe_fail", "event=net_claim_code");
        return APP_ERR_IO;
    }
    if (app_task_create(APP_TASK_PAIR, pair_task, NULL) != APP_OK) {
        APP_LOGE(TAG, "task_fail", "stage=create");
        return APP_ERR_NO_MEM;
    }
    s_started = true;
    APP_LOGI(TAG, "started", "code_len=%u", (unsigned)PAIR_CODE_LEN);
    return APP_OK;
}
