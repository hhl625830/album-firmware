/**
 * http_slot.c — HTTP 连接槽位与复用判据（纯逻辑实现，见 http_slot.h）
 *
 * 只用 libc。所有需要 ESP-IDF 的动作（init/close/set_url/set_header）都由
 * app_net.c 按本文件给出的 action 执行，判据本身可在 host 上穷举。
 */
#include "http_slot.h"

#include <string.h>

/* 复用时必须清掉的请求头。Accept / User-Agent 每次都会重设，所以不在列表里 ——
 * 它们不携带请求态。Host 由 set_url() 按 authority 重写，也不能删。 */
static const char *const VOLATILE_HEADERS[] = {
    "Authorization",
    "Idempotency-Key",
    "Content-Type",
    "Range",
    "X-Audio-Ms",
};

static int ci_char(int c)
{
    if (c >= 'A' && c <= 'Z') {
        return c + ('a' - 'A');
    }
    return c;
}

static bool ci_equal(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return a == b;
    }
    for (; *a != '\0' && *b != '\0'; a++, b++) {
        if (ci_char((unsigned char)*a) != ci_char((unsigned char)*b)) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

static bool same_host(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return a == b;
    }
    return ci_equal(a, b);
}

void http_slot_plan(const http_slot_view_t *in, http_slot_plan_t *out)
{
    if (in == NULL || out == NULL) {
        return;
    }
    out->index = -1;
    out->action = HTTP_SLOT_EPHEMERAL;

    if (in->owner == NULL) {
        return; /* 调度器未启动：不占槽，调用方用临时 client */
    }

    /* 1. 同任务重入：先找自己的槽。递归换令牌时内层先结束，不会双重占用。 */
    for (size_t i = 0; i < HTTP_SLOT_MAX; i++) {
        if (in->slot_owner[i] == in->owner) {
            out->index = (int)i;
            if (!in->slot_has_client[i]) {
                out->action = HTTP_SLOT_FRESH;
            } else if (in->slot_epoch[i] != in->link_epoch ||
                       !same_host(in->slot_host[i], in->req_host)) {
                /* Wi-Fi 断线重连后 socket 已死；或换到了另一个 host。
                 * 两种都只 close() 传输层，handle 与 psram 缓冲继续留着。 */
                out->action = HTTP_SLOT_REOPEN;
            } else {
                out->action = HTTP_SLOT_REUSE;
            }
            return;
        }
    }

    /* 2. 新任务占一个空槽。 */
    for (size_t i = 0; i < HTTP_SLOT_MAX; i++) {
        if (in->slot_owner[i] == NULL) {
            out->index = (int)i;
            out->action = HTTP_SLOT_FRESH;
            return;
        }
    }

    /* 3. 槽满：临时 client，正确性优先于握手收益。 */
}

uint32_t http_slot_next_epoch(uint32_t epoch)
{
    uint32_t next = epoch + 1U;
    return (next == 0U) ? 1U : next;
}

bool http_url_authority(const char *url, char *out, size_t cap)
{
    if (url == NULL || out == NULL || cap == 0U) {
        return false;
    }

    const char *p = url;
    const char *sep = strstr(p, "://");
    if (sep == NULL) {
        return false; /* 本工程请求都是绝对 URL；相对 URL 不该走到这里 */
    }
    p = sep + 3;

    const char *end = p;
    while (*end != '\0' && *end != '/' && *end != '?' && *end != '#') {
        end++;
    }
    const size_t len = (size_t)(end - p);
    if (len == 0U || len + 1U > cap) {
        return false;
    }
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

bool http_header_is_connection_close(const char *key, const char *value)
{
    if (!ci_equal(key, "Connection") || value == NULL) {
        return false;
    }

    /* Connection 是逗号分隔的 token 列表：keep-alive, close 也算关闭。 */
    const char *p = value;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            p++;
        }
        const char *start = p;
        while (*p != '\0' && *p != ',' && *p != ' ' && *p != '\t') {
            p++;
        }
        if (p > start) {
            const size_t len = (size_t)(p - start);
            if (len == 5U && ci_char((unsigned char)start[0]) == 'c' &&
                ci_char((unsigned char)start[1]) == 'l' &&
                ci_char((unsigned char)start[2]) == 'o' &&
                ci_char((unsigned char)start[3]) == 's' &&
                ci_char((unsigned char)start[4]) == 'e') {
                return true;
            }
        }
    }
    return false;
}

const char *const *http_slot_volatile_headers(size_t *count)
{
    if (count != NULL) {
        *count = sizeof(VOLATILE_HEADERS) / sizeof(VOLATILE_HEADERS[0]);
    }
    return VOLATILE_HEADERS;
}
