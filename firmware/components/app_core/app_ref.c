/**
 * app_ref.c — 固定槽引用计数池（技术方案 §4.2.4）
 *
 * 全部内存在 app_ref_pool_init() 里一次取完，运行期不再调用任何 malloc。
 * 槽数 4 是按并发上限算的：同一时刻最多 1 条 ASR 文本 + 1 条检索结果 + 1 条待重试，
 * 余 1 槽防抖动。真需要更多，说明状态机有重复入队缺陷，应该修状态机而不是加槽。
 */
#include "app_ref.h"

#include <inttypes.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"

#include "app_log.h"

static const char *TAG = "app_core";

struct app_ref {
    uint8_t *buf;
    uint32_t cap;
    uint32_t used;
    int32_t  refcnt;
    bool     spare;
};

static app_ref_t     s_pool[APP_REF_SLOTS];
static portMUX_TYPE  s_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t      s_alloc_fail;
static bool          s_ready;

app_err_t app_ref_pool_init(void)
{
    uint8_t i;

    if (s_ready) {
        return APP_OK;
    }
    memset(s_pool, 0, sizeof(s_pool));

    for (i = 0; i < (uint8_t)APP_REF_SLOTS; i++) {
        /* 句柄载荷是文本/JSON，机器不直接读它，放 PSRAM 即可；失败不阻断启动 */
        s_pool[i].buf = heap_caps_malloc(APP_REF_SLOT_BYTES, MALLOC_CAP_SPIRAM);
        if (s_pool[i].buf == NULL) {
            APP_LOGW(TAG, "ref_pool_degraded", "slots=%u bytes=%u",
                     (unsigned)i, (unsigned)APP_REF_SLOT_BYTES);
            s_ready = (i > 0); /* 至少一槽可用就启用通道二 */
            return s_ready ? APP_OK : APP_ERR_NO_MEM;
        }
        s_pool[i].cap = APP_REF_SLOT_BYTES;
        s_pool[i].spare = true;
        s_pool[i].refcnt = 0;
        s_pool[i].used = 0;
    }
    s_ready = true;
    APP_LOGI(TAG, "ref_pool_ok", "slots=%u slot_bytes=%u", (unsigned)APP_REF_SLOTS,
             (unsigned)APP_REF_SLOT_BYTES);
    return APP_OK;
}

app_err_t app_ref_alloc(size_t cap, app_ref_t **out)
{
    if (out == NULL || cap == 0 || cap > APP_REF_SLOT_BYTES) {
        return APP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!s_ready) {
        return APP_ERR_NOT_CACHED; /* 池未就绪，调用方回退值事件 */
    }

    app_ref_t *hit = NULL;
    taskENTER_CRITICAL(&s_lock);
    for (uint8_t i = 0; i < (uint8_t)APP_REF_SLOTS; i++) {
        if (s_pool[i].buf != NULL && s_pool[i].spare) {
            s_pool[i].spare = false;
            s_pool[i].used = 0;
            __atomic_store_n(&s_pool[i].refcnt, 1, __ATOMIC_RELEASE);
            hit = &s_pool[i];
            break;
        }
    }
    taskEXIT_CRITICAL(&s_lock);

    if (hit == NULL) {
        const uint32_t total = __atomic_add_fetch(&s_alloc_fail, 1U, __ATOMIC_RELAXED);
        if ((total % 32U) == 1U) {
            APP_LOGW(TAG, "ref_pool_full", "total=%" PRIu32, total);
        }
        return APP_ERR_BUSY;
    }
    *out = hit;
    return APP_OK;
}

uint8_t *app_ref_data(app_ref_t *h)
{
    return (h == NULL) ? NULL : h->buf;
}

size_t app_ref_cap(const app_ref_t *h)
{
    return (h == NULL) ? 0U : (size_t)h->cap;
}

app_err_t app_ref_commit(app_ref_t *h, size_t used)
{
    if (h == NULL || used == 0 || used > h->cap) {
        return APP_ERR_INVALID_ARG;
    }
    h->used = (uint32_t)used;
    return APP_OK;
}

size_t app_ref_len(const app_ref_t *h)
{
    return (h == NULL) ? 0U : (size_t)h->used;
}

app_ref_t *app_ref_acquire(app_ref_t *h)
{
    if (h == NULL) {
        return NULL;
    }
    int32_t cur = __atomic_load_n(&h->refcnt, __ATOMIC_ACQUIRE);
    do {
        if (cur <= 0) {
            return NULL; /* 已被回收 */
        }
    } while (!__atomic_compare_exchange_n(&h->refcnt, &cur, cur + 1, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return h;
}

void app_ref_release(app_ref_t *h)
{
    if (h == NULL) {
        return;
    }
    if (__atomic_sub_fetch(&h->refcnt, 1, __ATOMIC_ACQ_REL) <= 0) {
        taskENTER_CRITICAL(&s_lock);
        h->used = 0;
        h->spare = true; /* 下次 alloc 复用，缓冲内容不清零，避免无意义的 8KB memset */
        taskEXIT_CRITICAL(&s_lock);
    }
}

uint8_t app_ref_used_slots(void)
{
    uint8_t n = 0;
    taskENTER_CRITICAL(&s_lock);
    for (uint8_t i = 0; i < (uint8_t)APP_REF_SLOTS; i++) {
        if (s_pool[i].buf != NULL && !s_pool[i].spare) {
            n++;
        }
    }
    taskEXIT_CRITICAL(&s_lock);
    return n;
}

uint32_t app_ref_alloc_fail_count(void)
{
    return __atomic_load_n(&s_alloc_fail, __ATOMIC_RELAXED);
}
