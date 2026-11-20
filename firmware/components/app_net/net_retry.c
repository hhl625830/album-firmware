/**
 * net_retry.c — 重试与退避策略（见 net_retry.h）
 */
#include "net_retry.h"

#include <stddef.h>

net_action_t net_classify_status(int http_status)
{
    if (http_status >= 200 && http_status < 300) {
        return NET_ACT_OK;
    }
    if (http_status == 401 || http_status == 403) {
        return NET_ACT_AUTH;
    }
    if (http_status == 404) {
        return NET_ACT_FAIL;
    }
    if (http_status == 408 || http_status == 425 || http_status == 429) {
        return NET_ACT_RETRY;
    }
    if (http_status >= 500 && http_status < 600) {
        return NET_ACT_RETRY;
    }
    /* 含 status <= 0（没拿到响应）与其余 4xx */
    return (http_status <= 0) ? NET_ACT_RETRY : NET_ACT_FAIL;
}

void net_backoff_init(net_backoff_t *b, uint32_t base_ms, uint32_t cap_ms, uint32_t seed)
{
    if (b == NULL) {
        return;
    }
    b->base_ms = base_ms ? base_ms : 500U;
    b->cap_ms = cap_ms ? cap_ms : 30000U;
    if (b->cap_ms < b->base_ms) {
        b->cap_ms = b->base_ms;
    }
    b->rnd = seed ? seed : 0x9E3779B9U; /* 0 种子会退化成固定序列，替换成奇数常量 */
    b->n = 0;
}

uint32_t net_backoff_nominal_ms(const net_backoff_t *b)
{
    if (b == NULL) {
        return 0;
    }
    const uint32_t shift = (b->n > NET_BACKOFF_MAX_SHIFT) ? NET_BACKOFF_MAX_SHIFT : b->n;
    const uint64_t scaled = (uint64_t)b->base_ms << shift;
    return (scaled > b->cap_ms) ? b->cap_ms : (uint32_t)scaled;
}

uint32_t net_backoff_next_ms(net_backoff_t *b)
{
    if (b == NULL) {
        return 0;
    }

    const uint32_t nominal = net_backoff_nominal_ms(b);

    /* xorshift32：设备上不需要密码学随机，只要不同设备不同相位 */
    b->rnd ^= b->rnd << 13;
    b->rnd ^= b->rnd >> 17;
    b->rnd ^= b->rnd << 5;
    const uint32_t pct = 80U + (b->rnd % 41U); /* 80..120，步长 1% */

    const uint64_t jittered = ((uint64_t)nominal * pct) / 100U;

    if (b->n < 255U) {
        b->n++;
    }

    /* 抖动后仍不得越过上限（否则上限形同虚设） */
    const uint64_t capped = (jittered > b->cap_ms) ? b->cap_ms : jittered;
    return (uint32_t)capped;
}

void net_backoff_on_success(net_backoff_t *b)
{
    if (b != NULL) {
        b->n = 0;
    }
}

uint8_t net_backoff_attempts(const net_backoff_t *b)
{
    return (b == NULL) ? 0 : b->n;
}
