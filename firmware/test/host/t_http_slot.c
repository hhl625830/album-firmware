/**
 * t_http_slot.c — HTTP 连接槽位判据的 host 穷举
 *
 * 这里错了不会崩，只会表现为「OTA 分片全乱 / 下一条请求带着上一条的令牌」
 * 这种现场极难复现的问题，所以必须在 host 上把判据穷举完。
 */
#include "t.h"

#include "http_slot.h"

static int owner_a;
static int owner_b;

static void view_reset(http_slot_view_t *v)
{
    memset(v, 0, sizeof(*v));
    v->link_epoch = 7U;
}

static void test_authority(void)
{
    t_begin("http_url_authority");

    char buf[64];

    t_true(http_url_authority("https://api.example.com:8443/v1/devices/token?a=1", buf, sizeof(buf)), "https authority ok");
    t_eq_str(buf, "api.example.com:8443", "https authority value");

    t_true(http_url_authority("http://127.0.0.1:8000", buf, sizeof(buf)), "no path ok");
    t_eq_str(buf, "127.0.0.1:8000", "no path value");

    t_true(http_url_authority("https://cdn.example.com/a.bin?X-Amz-Signature=abc#frag", buf, sizeof(buf)), "query/fragment ok");
    t_eq_str(buf, "cdn.example.com", "query ignored");

    t_true(http_url_authority("HTTPS://API.EXAMPLE.COM/v1", buf, sizeof(buf)), "upper scheme ok");
    t_eq_str(buf, "API.EXAMPLE.COM", "authority preserved verbatim");

    t_true(!http_url_authority("/relative/path", buf, sizeof(buf)), "relative rejected");
    t_true(!http_url_authority("https:///v1", buf, sizeof(buf)), "empty host rejected");
    t_true(!http_url_authority("https://api.example.com", buf, 4U), "short buffer rejected");
    t_true(!http_url_authority(NULL, buf, sizeof(buf)), "null url rejected");
    t_true(!http_url_authority("https://api.example.com", NULL, sizeof(buf)), "null out rejected");
    t_true(!http_url_authority("https://api.example.com", buf, 0U), "zero cap rejected");
}

static void test_slot_plan(void)
{
    t_begin("http_slot_plan");

    http_slot_view_t v;
    http_slot_plan_t p;

    /* 新任务占空槽 */
    view_reset(&v);
    v.owner = &owner_a;
    v.req_host = "api.example.com";
    http_slot_plan(&v, &p);
    t_eq_int(p.index, 0, "first task takes slot 0");
    t_eq_int(p.action, HTTP_SLOT_FRESH, "empty slot -> FRESH");

    /* 同任务第二次：槽里有 client、代际/host 未变 -> REUSE */
    v.slot_owner[0] = &owner_a;
    v.slot_has_client[0] = true;
    v.slot_epoch[0] = v.link_epoch;
    v.slot_host[0] = "api.example.com";
    http_slot_plan(&v, &p);
    t_eq_int(p.index, 0, "same task reuses slot 0");
    t_eq_int(p.action, HTTP_SLOT_REUSE, "same link same host -> REUSE");

    /* query 变化不属于 host 变化：authority 相同就继续复用 */
    v.req_host = "api.example.com";
    http_slot_plan(&v, &p);
    t_eq_int(p.action, HTTP_SLOT_REUSE, "query-only change -> REUSE");

    /* Wi-Fi 重连：代际变了 -> REOPEN */
    v.link_epoch = http_slot_next_epoch(v.link_epoch);
    http_slot_plan(&v, &p);
    t_eq_int(p.action, HTTP_SLOT_REOPEN, "epoch bump -> REOPEN");

    /* 换 host（base_url -> CDN）-> REOPEN */
    v.link_epoch = 7U;
    v.req_host = "cdn.example.com";
    http_slot_plan(&v, &p);
    t_eq_int(p.action, HTTP_SLOT_REOPEN, "host change -> REOPEN");

    /* host 大小写差异不触发重开 */
    v.req_host = "API.EXAMPLE.COM";
    http_slot_plan(&v, &p);
    t_eq_int(p.action, HTTP_SLOT_REUSE, "case-insensitive host -> REUSE");

    /* 槽在位但 client 尚未 init -> FRESH（换令牌递归的窗口） */
    v.slot_has_client[0] = false;
    v.req_host = "api.example.com";
    http_slot_plan(&v, &p);
    t_eq_int(p.action, HTTP_SLOT_FRESH, "no client yet -> FRESH");

    /* 第二个任务占另一个槽 */
    v.slot_has_client[0] = true;
    v.owner = &owner_b;
    http_slot_plan(&v, &p);
    t_eq_int(p.index, 1, "second task takes slot 1");
    t_eq_int(p.action, HTTP_SLOT_FRESH, "second slot -> FRESH");

    /* 两个槽都占用：各自仍命中自己的槽，不会串线 */
    v.slot_owner[1] = &owner_b;
    v.slot_has_client[1] = true;
    v.slot_epoch[1] = v.link_epoch;
    v.slot_host[1] = "cdn.example.com";
    v.owner = &owner_a;
    v.req_host = "api.example.com";
    http_slot_plan(&v, &p);
    t_eq_int(p.index, 0, "task A still slot 0");
    v.owner = &owner_b;
    v.req_host = "cdn.example.com";
    http_slot_plan(&v, &p);
    t_eq_int(p.index, 1, "task B still slot 1");

    /* 槽满：降级临时 client，不返回越界 index */
    for (size_t i = 0; i < HTTP_SLOT_MAX; i++) {
        v.slot_owner[i] = &owner_a;
    }
    v.owner = &owner_b;
    http_slot_plan(&v, &p);
    t_eq_int(p.index, -1, "full table -> no slot");
    t_eq_int(p.action, HTTP_SLOT_EPHEMERAL, "full table -> EPHEMERAL");

    /* 调度器未启动：不占槽 */
    view_reset(&v);
    v.owner = NULL;
    http_slot_plan(&v, &p);
    t_eq_int(p.action, HTTP_SLOT_EPHEMERAL, "null owner -> EPHEMERAL");

    /* 空输入不崩 */
    http_slot_plan(NULL, &p);
    http_slot_plan(&v, NULL);
    t_true(true, "null view/plan tolerated");
}

static void test_epoch(void)
{
    t_begin("http_slot_next_epoch");

    t_eq_int((long)http_slot_next_epoch(1U), 2, "1 -> 2");
    t_eq_int((long)http_slot_next_epoch(0xFFFFFFFFU), 1, "wrap skips 0");
    t_eq_int((long)http_slot_next_epoch(0U), 1, "0 -> 1");
}

static void test_connection_close(void)
{
    t_begin("http_header_is_connection_close");

    t_true(http_header_is_connection_close("Connection", "close"), "bare close");
    t_true(http_header_is_connection_close("connection", "CLOSE"), "case-insensitive key/value");
    t_true(http_header_is_connection_close("Connection", "keep-alive, close"), "token in list");
    t_true(http_header_is_connection_close("Connection", "close, keep-alive"), "token first");
    t_true(http_header_is_connection_close("Connection", "  close  "), "whitespace padded");

    t_true(!http_header_is_connection_close("Connection", "keep-alive"), "keep-alive is not close");
    t_true(!http_header_is_connection_close("Connection", "closer"), "substring is not token");
    t_true(!http_header_is_connection_close("Content-Type", "close"), "wrong key");
    t_true(!http_header_is_connection_close("Connection", NULL), "null value");
    t_true(!http_header_is_connection_close(NULL, "close"), "null key");
}

static void test_volatile_headers(void)
{
    t_begin("http_slot_volatile_headers");

    size_t n = 0U;
    const char *const *h = http_slot_volatile_headers(&n);
    t_true(h != NULL, "non-null list");
    t_eq_int((long)n, 5, "five volatile headers");

    const char *want[] = {
        "Authorization", "Idempotency-Key", "Content-Type", "Range", "X-Audio-Ms"
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        bool found = false;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(h[j], want[i]) == 0) {
                found = true;
                break;
            }
        }
        t_true(found, want[i]);
    }

    t_true(http_slot_volatile_headers(NULL) != NULL, "null count tolerated");
}

int main(void)
{
    test_authority();
    test_slot_plan();
    test_epoch();
    test_connection_close();
    test_volatile_headers();
    return t_summary();
}
