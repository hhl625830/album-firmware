/**
 * ble_frag.c — 凭据分片拼装的纯逻辑实现（见 ble_frag.h）
 *
 * 两条不变量，改这个文件前先读：
 *
 *  1. 会话判协议只在「会话未开始」时做一次。v1 的 body 里可能出现 0xA5
 *     （UTF-8 多字节 SSID 的续字节范围 0x80..0xBF 含 0xA5），如果每片都判
 *     magic，就会把一片正常数据当成 v2 首片，整包凭据直接废掉。
 *  2. v2 只对「seq 严格等于期望」的片写入；seq 小的是 ACK 丢失导致的重发，
 *     幂等确认即可；seq 大的是中间片丢了，必须让手机回退重传那一片，
 *     否则缓冲里会留下一个永不填满的洞。
 */
#include "ble_frag.h"

#include <string.h>

void ble_frag_reset(ble_frag_t *f)
{
    memset(f, 0, sizeof(*f));
}

static ble_frag_rc_t feed_v1(ble_frag_t *f, const uint8_t *p, uint16_t n, uint16_t cap)
{
    if (f->total == 0) {
        if (n == 0) {
            return BLE_FRAG_NEED_MORE;
        }
        /* v1 首片第 0 字节是 body 总长；0xA5 已被判为 v2，不会到这里 */
        const uint8_t total = p[0];
        if (total == 0 || total >= cap) {
            return BLE_FRAG_BAD;
        }
        f->v2 = false;
        f->total = total;
        f->have = 0;
        f->next_seq = 0;
        p++;
        n--;
    }

    if (n == 0) {
        return BLE_FRAG_NEED_MORE;
    }
    /* 多出来的字节丢弃：与旧实现逐字节一致，不让上游拼接错误污染缓冲尾部 */
    const uint16_t room = (uint16_t)(f->total - f->have);
    if (n > room) {
        n = room;
    }
    memcpy(f->buf + f->have, p, n);
    f->have = (uint16_t)(f->have + n);
    return (f->have >= f->total) ? BLE_FRAG_COMPLETE : BLE_FRAG_NEED_MORE;
}

static ble_frag_rc_t feed_v2(ble_frag_t *f, const uint8_t *p, uint16_t n,
                             uint16_t cap, uint8_t *ack_seq, uint8_t *ack_code)
{
    if (n < 3) {
        *ack_seq = 0;
        *ack_code = BLE_FRAG_ACK_BAD_TOTAL;
        return BLE_FRAG_BAD;
    }
    const uint8_t seq   = p[1];
    const uint8_t total = p[2];
    const uint8_t *body = p + 3;
    uint16_t body_len = (uint16_t)(n - 3);

    if (f->total == 0) {
        /* 会话首片：seq 必须是 0。重复首片（ACK 丢了）在这里会被判乱序，
         * 手机侧按 OUT_OF_ORDER 里带回的 0 重发，行为与 DUP 等价。 */
        if (seq != 0) {
            *ack_seq = 0;
            *ack_code = BLE_FRAG_ACK_OUT_OF_ORDER;
            return BLE_FRAG_OUT_OF_ORDER;
        }
        if (total == 0 || total >= cap) {
            *ack_seq = 0;
            *ack_code = BLE_FRAG_ACK_BAD_TOTAL;
            return BLE_FRAG_BAD;
        }
        f->v2 = true;
        f->total = total;
        f->have = 0;
        f->next_seq = 0;
    } else {
        if (seq < f->next_seq) {
            /* ACK 丢了导致手机重发旧片：幂等确认，绝不重复写进缓冲 */
            *ack_seq = seq;
            *ack_code = BLE_FRAG_ACK_DUP;
            return BLE_FRAG_DUP;
        }
        if (seq > f->next_seq) {
            /* 中间片丢了：把期望序号带回，手机跳回去重发那一片 */
            *ack_seq = (uint8_t)f->next_seq;
            *ack_code = BLE_FRAG_ACK_OUT_OF_ORDER;
            return BLE_FRAG_OUT_OF_ORDER;
        }
        if (total != f->total) {
            *ack_seq = seq;
            *ack_code = BLE_FRAG_ACK_BAD_TOTAL;
            return BLE_FRAG_BAD;
        }
    }

    const uint16_t room = (uint16_t)(f->total - f->have);
    if (body_len > room) {
        body_len = room;
    }
    memcpy(f->buf + f->have, body, body_len);
    f->have = (uint16_t)(f->have + body_len);
    f->next_seq = (uint8_t)(f->next_seq + 1);

    *ack_seq = seq;
    *ack_code = BLE_FRAG_ACK_OK;
    return (f->have >= f->total) ? BLE_FRAG_COMPLETE : BLE_FRAG_NEED_MORE;
}

ble_frag_rc_t ble_frag_feed(ble_frag_t *f, const uint8_t *p, uint16_t n,
                            uint16_t cap, uint8_t *ack_seq, uint8_t *ack_code)
{
    if (ack_seq != NULL) {
        *ack_seq = 0;
    }
    if (ack_code != NULL) {
        *ack_code = 0xFF; /* v1 无 ACK */
    }
    if (f == NULL || p == NULL || n == 0 || cap == 0 || cap > BLE_FRAG_BUF_MAX) {
        return BLE_FRAG_BAD;
    }

    /* 协议只在会话开始时判一次：见文件头不变量 1。
     * 唯一的例外是 v2 会话收到非 MAGIC 首片 —— 那是手机 ACK 超时后整包降级 v1，
     * 必须先丢掉半包 v2 会话再按 v1 重开，否则拿 v1 的 [total][body] 去喂 v2
     * 会把 total 当 seq、body 首字节当 total，整包拼废。v1 会话绝不 reverse 判，
     * 因为 v1 的 body 里合法地可能出现 0xA5（中文 SSID 的 UTF-8 续字节）。 */
    if (f->total != 0 && f->v2 && p[0] != BLE_FRAG_MAGIC) {
        ble_frag_reset(f);
        return feed_v1(f, p, n, cap);
    }
    if (f->total == 0) {
        return (p[0] == BLE_FRAG_MAGIC)
                   ? feed_v2(f, p, n, cap, ack_seq, ack_code)
                   : feed_v1(f, p, n, cap);
    }
    return f->v2 ? feed_v2(f, p, n, cap, ack_seq, ack_code)
                 : feed_v1(f, p, n, cap);
}
