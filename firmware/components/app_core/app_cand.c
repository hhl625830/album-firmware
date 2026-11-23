/**
 * app_cand.c — 候选表的唯一写者（技术方案 §5.3）
 *
 * 这一层只管三件事：加锁、订阅事件、把解析结果交给 cand_table。
 * 表算术（页码 clamp、越界、翻页）全在 `cand_table.c` —— 那里没有锁也没有事件，
 * 所以能在 host 上被断言，而页码算错正是"翻页失灵"的唯一来源。
 *
 * 为什么解析不放 ui_model：候选是业务数据，视图模型只该知道"有几张"。
 * 两份拷贝迟早不同步，而症状是"点了第 3 张出来第 4 张"，根本无法从日志定位。
 */
#include "app_cand.h"

#include <string.h>

#include "app_core.h"
#include "app_event.h"
#include "app_ref.h"
#include "cand_table.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app_cand";

static cand_table_t s_tab;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void on_event(const app_event_t *ev, void *ctx)
{
    (void)ctx;
    if (ev == NULL) {
        return;
    }

    switch (ev->id) {
    case EV_SEARCH_RESULT: {
        /* 句柄归总线所有，分发结束由总线 release；这里只读，不 acquire */
        app_search_result_t parsed;
        memset(&parsed, 0, sizeof(parsed));
        const app_ref_t *h = (const app_ref_t *)ev->p.ptr;
        const app_err_t err = (h != NULL)
                                  ? app_search_parse(app_ref_data((app_ref_t *)h), app_ref_len(h), &parsed)
                                  : APP_ERR_INVALID_ARG;

        taskENTER_CRITICAL(&s_lock);
        if (err == APP_OK) {
            cand_table_set(&s_tab, &parsed);
        } else {
            /* 拒绝而不是跳过非法项：半个列表会让屏上张数与云端不一致 */
            cand_table_reset(&s_tab);
        }
        taskEXIT_CRITICAL(&s_lock);

        if (err != APP_OK) {
            APP_LOGE(TAG, "payload_bad", "err=%d len=%u", (int)err,
                     (unsigned)((h != NULL) ? app_ref_len(h) : 0));
        } else {
            APP_LOGI(TAG, "set", "count=%u pages=%u", (unsigned)parsed.count,
                     (unsigned)app_cand_pages_of(parsed.count));
        }
        break;
    }

    case EV_SEARCH_START:
    case EV_SEARCH_NOT_FOUND:
    case EV_SEARCH_DEGRADED:
        /* 三种情形都必须立刻作废旧候选：
         *   START     —— 否则「正在查找」的画面上还留着能点的上一轮缩略图；
         *   NOT_FOUND —— 否则「没有找到」下面挂着可点的图；
         *   DEGRADED  —— 降级回答不带列表，留着就是张冠李戴。 */
        taskENTER_CRITICAL(&s_lock);
        cand_table_reset(&s_tab);
        taskEXIT_CRITICAL(&s_lock);
        break;

    default:
        break;
    }
}

app_err_t app_cand_init(void)
{
    taskENTER_CRITICAL(&s_lock);
    cand_table_reset(&s_tab);
    taskEXIT_CRITICAL(&s_lock);

    static const app_event_id_t subs[] = {
        EV_SEARCH_RESULT,
        EV_SEARCH_START,
        EV_SEARCH_NOT_FOUND,
        EV_SEARCH_DEGRADED,
    };
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        const app_err_t err = app_event_subscribe(subs[i], on_event, NULL);
        if (err != APP_OK) {
            APP_LOGE(TAG, "subscribe_fail", "id=%d err=%d", (int)subs[i], (int)err);
            return err;
        }
    }
    APP_LOGI(TAG, "ready", "per_page=%u", (unsigned)APP_CAND_PER_PAGE);
    return APP_OK;
}

uint8_t app_cand_count(void)
{
    taskENTER_CRITICAL(&s_lock);
    const uint8_t n = cand_table_count(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
    return n;
}

app_err_t app_cand_get(app_search_result_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    *out = s_tab.res;
    taskEXIT_CRITICAL(&s_lock);
    return APP_OK;
}

app_err_t app_cand_at(uint8_t index, char *buf, size_t cap)
{
    if (buf == NULL || cap == 0U) {
        return APP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    const bool ok = cand_table_at(&s_tab, index, buf, cap);
    taskEXIT_CRITICAL(&s_lock);
    return ok ? APP_OK : APP_ERR_INVALID_ARG;
}

void app_cand_clear(void)
{
    taskENTER_CRITICAL(&s_lock);
    cand_table_reset(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
}

uint8_t app_cand_page(void)
{
    taskENTER_CRITICAL(&s_lock);
    const uint8_t p = cand_table_page(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
    return p;
}

uint8_t app_cand_page_count(void)
{
    taskENTER_CRITICAL(&s_lock);
    const uint8_t pages = cand_table_pages(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
    return pages;
}

app_err_t app_cand_set_page(uint8_t page)
{
    taskENTER_CRITICAL(&s_lock);
    cand_table_goto(&s_tab, page);
    taskEXIT_CRITICAL(&s_lock);
    return APP_OK;
}

void app_cand_page_next(void)
{
    taskENTER_CRITICAL(&s_lock);
    cand_table_next(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
}

void app_cand_page_prev(void)
{
    taskENTER_CRITICAL(&s_lock);
    cand_table_prev(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
}

/* ------------------------------------------------------------ 选择态 */

bool app_cand_selecting(void)
{
    taskENTER_CRITICAL(&s_lock);
    const bool on = cand_table_selecting(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
    return on;
}

bool app_cand_select_begin(void)
{
    const uint32_t now = app_core_uptime_ms();
    taskENTER_CRITICAL(&s_lock);
    const bool ok = cand_table_select_begin(&s_tab, now);
    taskEXIT_CRITICAL(&s_lock);
    return ok;
}

void app_cand_select_end(void)
{
    taskENTER_CRITICAL(&s_lock);
    cand_table_select_end(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
}

void app_cand_select_touch(void)
{
    const uint32_t now = app_core_uptime_ms();
    taskENTER_CRITICAL(&s_lock);
    cand_table_select_touch(&s_tab, now);
    taskEXIT_CRITICAL(&s_lock);
}

bool app_cand_select_poll(void)
{
    const uint32_t now = app_core_uptime_ms();
    taskENTER_CRITICAL(&s_lock);
    const bool expired = cand_table_select_expire(&s_tab, now, APP_CAND_SELECT_IDLE_MS);
    const uint8_t n = cand_table_count(&s_tab);
    taskEXIT_CRITICAL(&s_lock);
    if (expired) {
        /* 这条要打：否则现场只会看到「条子自己没了」，无法分辨是超时还是被清表 */
        APP_LOGI(TAG, "select_idle_off", "count=%u idle_ms=%u", (unsigned)n,
                 (unsigned)APP_CAND_SELECT_IDLE_MS);
    }
    return expired;
}
