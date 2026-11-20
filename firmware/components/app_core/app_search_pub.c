/**
 * app_search_pub.c — 检索事件的生产者（依赖事件总线 + 句柄池）
 *
 * 与 `app_search.c` 分工：那里是「字节 → 结构」的纯解析（host 可测），
 * 这里是「结构 → 事件」。合并的话，那支纯逻辑单测就得拖进 FreeRTOS。
 *
 * 载荷格式由 app_search.h 定义，这里逐字照抄、不另立字段：
 *   [0]=count, [1 + 36*i ..]=uuid, [1 + 36*count]=flags，定长无分隔符。
 * flags 恒写（可以为 0）：见下面 app_search_publish_result 里的理由。
 */
#include "app_search.h"

#include <string.h>

#include "app_event.h"
#include "app_log.h"
#include "app_ref.h"

static const char *TAG = "app_search_pub";

app_err_t app_search_publish_start(void)
{
    app_event_t ev = {0};
    ev.id = EV_SEARCH_START;
    return app_event_post(&ev);
}

app_err_t app_search_publish_not_found(void)
{
    app_event_t ev = {0};
    ev.id = EV_SEARCH_NOT_FOUND;
    return app_event_post(&ev);
}

app_err_t app_search_publish_result(const app_search_result_t *r)
{
    if (r == NULL || r->count == 0U || r->count > APP_SEARCH_MAX) {
        return APP_ERR_INVALID_ARG;
    }

    /* 载荷 = 定长候选表 + 尾部 1 字节 flags。**恒写**尾部字节（值可以为 0）：
     * 时写时不写会让「len 是否够读 flags」变成一条与内容相关的隐式约定，
     * 而解析端无从判断该不该读。恒写则「有 flags 字节」永远成立。 */
    const size_t len = APP_SEARCH_FLAGS_OFF(r->count) + 1U;

    app_ref_t *h = NULL;
    app_err_t  err = app_ref_alloc(len, &h);
    if (err != APP_OK) {
        APP_LOGW(TAG, "ref_alloc_fail", "err=%d count=%u", (int)err, (unsigned)r->count);
        return err;
    }

    uint8_t *p = app_ref_data(h);
    p[0] = r->count;
    for (uint8_t i = 0; i < r->count; i++) {
        /* 只拷定长 36 字节：结构里的 id 是 NUL 结尾的 37 字节，
         * 连 NUL 一起拷会让「第 i 项偏移」变成非算术关系，解析端就得扫描 */
        memcpy(p + 1U + (size_t)i * APP_SEARCH_ID_LEN, r->asset_id[i], APP_SEARCH_ID_LEN);
    }
    p[APP_SEARCH_FLAGS_OFF(r->count)] = r->flags;

    err = app_ref_commit(h, len);
    if (err != APP_OK) {
        app_ref_release(h);
        APP_LOGW(TAG, "ref_commit_fail", "err=%d len=%u", (int)err, (unsigned)len);
        return err;
    }

    /* 成功即所有权移交队列（分发结束由总线 release）；失败要自己还回去，
     * post_ref 在队列满时**不**释放句柄 */
    err = app_event_post_ref(EV_SEARCH_RESULT, h);
    if (err != APP_OK) {
        app_ref_release(h);
        APP_LOGW(TAG, "post_fail", "err=%d", (int)err);
    }
    return err;
}
