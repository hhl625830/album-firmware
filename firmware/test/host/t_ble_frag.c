/**
 * t_ble_frag.c — BLE 分片判据穷举（v1 兼容 + v2 序号/ACK）
 *
 * 这里测的不是「正常拼对」，而是现场真正会发生的错法：
 *   - 丢一片后手机重传，重片不能写进缓冲两次；
 *   - ACK 丢了导致重传旧片，必须幂等确认而不是把会话打回原点；
 *   - 跳片（第 2 片没到就写第 3 片）必须把期望 seq 带回；
 *   - v1 的 body 里出现 0xA5（中文 SSID 的 UTF-8 续字节完全可能）不能被误判成 v2。
 * 这些错在真机上都表现为「手机说成功、相框密码错」，没有日志可查。
 */
#include "t.h"

#include "ble_frag.h"

#define CAP 96u

/** 造 v2 片：[A5][seq][total][payload] */
static uint16_t mkfrag(uint8_t *out, uint8_t seq, uint8_t total,
                       const uint8_t *body, uint16_t offset, uint16_t len)
{
    out[0] = BLE_FRAG_MAGIC;
    out[1] = seq;
    out[2] = total;
    if (len > BLE_FRAG_PAYLOAD_MAX) len = BLE_FRAG_PAYLOAD_MAX;
    memcpy(out + 3, body + offset, len);
    return (uint16_t)(len + 3);
}

int main(void)
{
    uint8_t seq = 0xFF;
    uint8_t code = 0xFF;
    ble_frag_rc_t rc;
    t_begin("ble_frag");

    /* 1. v1 逐字节兼容：首片 [total][15B]，后续裸 15B，无 ACK */
    {
        const uint8_t body[] = "home\0password123";
        const uint8_t total = (uint8_t)(sizeof(body) - 1);
        uint8_t first[1 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        first[0] = total;
        memcpy(first + 1, body, 15);
        rc = ble_frag_feed(&f, first, 16, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_NEED_MORE, "v1 first need more");
        t_eq_int(code, 0xFF, "v1 不产生 ACK");
        t_eq_int(f.total, total, "v1 total 取自首字节");
        rc = ble_frag_feed(&f, body + 15, (uint16_t)(total - 15), CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "v1 last complete");
        t_true(memcmp(f.buf, body, total) == 0, "v1 body 拼对");
        t_eq_int(code, 0xFF, "v1 末片也无 ACK");
    }

    /* 2. v1 后续片首字节恰为 0xA5（中文 SSID 的 UTF-8 续字节）不得误判成 v2 */
    {
        uint8_t body[20];
        ble_frag_t f;
        uint16_t i;
        for (i = 0; i < sizeof(body); i++) body[i] = (uint8_t)('a' + i);
        body[15] = BLE_FRAG_MAGIC; /* 落在新片第 0 字节 */
        ble_frag_reset(&f);
        /* v1 首片带 total 头 + 15B body */
        uint8_t first[16];
        first[0] = (uint8_t)sizeof(body);
        memcpy(first + 1, body, 15);
        rc = ble_frag_feed(&f, first, sizeof(first), CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_NEED_MORE, "含 A5 的 v1 首片仍按 v1");
        rc = ble_frag_feed(&f, body + 15, 5, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "A5 数据片未被当成 v2 首片");
        t_true(memcmp(f.buf, body, sizeof(body)) == 0, "A5 字节原样保留");
    }

    /* 3. v2 顺序两片 + 每片 ACK_OK */
    {
        const uint8_t body[] = "abcdefghijklmnopqrstuvwxyz";
        const uint8_t total = (uint8_t)(sizeof(body) - 1);
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 0, total, body, 0, 15);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_NEED_MORE, "v2 seq0 need more");
        t_eq_int(seq, 0, "ACK seq=0");
        t_eq_int(code, BLE_FRAG_ACK_OK, "ACK_OK seq0");
        n = mkfrag(frag, 1, total, body, 15, 11);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "v2 seq1 complete");
        t_eq_int(seq, 1, "ACK seq=1");
        t_eq_int(code, BLE_FRAG_ACK_OK, "ACK_OK seq1");
        t_true(memcmp(f.buf, body, total) == 0, "v2 body 拼对");
    }

    /* 4. ACK 丢失导致重片：DUP + 缓冲不重复写 */
    {
        const uint8_t body[] = "0123456789abcdefghij";
        const uint8_t total = (uint8_t)(sizeof(body) - 1);
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 0, total, body, 0, 15);
        (void)ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_DUP, "重片判 DUP");
        t_eq_int(code, BLE_FRAG_ACK_DUP, "回 ACK_DUP 让手机继续");
        t_eq_int(f.have, 15, "重片不重复写");
        t_eq_int(f.next_seq, 1, "重片不推进序号");
        n = mkfrag(frag, 1, total, body, 15, 5);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "重片后仍能收齐");
        t_true(memcmp(f.buf, body, total) == 0, "重片后 body 正确");
    }

    /* 5. 跳片：第 3 片先到 → OUT_OF_ORDER，ACK 带回期望 seq=1 */
    {
        const uint8_t body[] = "ABCDEFGHIJKLMNOPQRST";
        const uint8_t total = (uint8_t)(sizeof(body) - 1);
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 0, total, body, 0, 15);
        (void)ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        n = mkfrag(frag, 2, total, body, 0, 5); /* 假装第 1 片丢了 */
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_OUT_OF_ORDER, "跳片判 OUT_OF_ORDER");
        t_eq_int(seq, 1, "ACK 带回期望 seq=1");
        t_eq_int(code, BLE_FRAG_ACK_OUT_OF_ORDER, "ACK 码正确");
        t_eq_int(f.have, 15, "跳片不写缓冲");
        n = mkfrag(frag, 1, total, body, 15, 5);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "补上期望片后收齐");
        t_true(memcmp(f.buf, body, total) == 0, "跳过片未被写进 body");
    }

    /* 6. 首片 seq!=0 → 期望 0；total 非法 → BAD_TOTAL */
    {
        const uint8_t body[] = "xyz";
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 3, 3, body, 0, 3);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_OUT_OF_ORDER, "首片 seq!=0 被拦");
        t_eq_int(seq, 0, "首片期望 seq=0");
        n = mkfrag(frag, 0, 0, body, 0, 3);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_BAD, "total=0 拒绝");
        t_eq_int(code, BLE_FRAG_ACK_BAD_TOTAL, "BAD_TOTAL 回给手机");
        n = mkfrag(frag, 0, (uint8_t)CAP, body, 0, 3);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_BAD, "total==cap 拒绝（要给 NUL 留位）");
    }

    /* 7. 后续片 total 与首片不一致 → BAD（防止跨包混拼） */
    {
        const uint8_t body[] = "0123456789abcdefghij";
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 0, 20, body, 0, 15);
        (void)ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        n = mkfrag(frag, 1, 21, body, 15, 5);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_BAD, "后续片 total 不一致被拒");
        t_eq_int(code, BLE_FRAG_ACK_BAD_TOTAL, "回 BAD_TOTAL");
    }

    /* 8. 末片 payload 超长被截断到 total，仍能收齐且不多写 */
    {
        uint8_t body[31];
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        uint16_t i;
        memcpy(body, "0123456789abcdef", 16);
        for (i = 16; i < sizeof(body); i++) body[i] = 'x';
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 0, 16, body, 0, 15);
        (void)ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        n = mkfrag(frag, 1, 16, body, 15, 15); /* 声明 15B，实际只剩 1B room */
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "超长末片被截断后收齐");
        t_eq_int(f.have, 16, "没有写超 total");
        t_true(memcmp(f.buf, body, 16) == 0, "截断后 body 仍正确");
    }

    /* 9. reset 后可重开会话；断链/收齐都必须 reset */
    {
        const uint8_t body[] = "ok";
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 0, 2, body, 0, 2);
        (void)ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(f.total, 2, "会话已建立");
        ble_frag_reset(&f);
        t_eq_int(f.total, 0, "reset 清 total");
        t_eq_int(f.next_seq, 0, "reset 清序号");
        t_eq_int(f.v2, 0, "reset 清协议标记");
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "reset 后能重开新会话");
    }

    /* 10. v2 会话中途降级 v1：ACK 丢了但固件已收到首片，手机整包重发必须能接住 */
    {
        const uint8_t body[] = "home\0password123";
        const uint8_t total = (uint8_t)(sizeof(body) - 1);
        uint8_t frag[3 + BLE_FRAG_PAYLOAD_MAX];
        uint8_t v1first[1 + BLE_FRAG_PAYLOAD_MAX];
        ble_frag_t f;
        ble_frag_reset(&f);
        uint16_t n = mkfrag(frag, 0, total, body, 0, 15);
        rc = ble_frag_feed(&f, frag, n, CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_NEED_MORE, "v2 首片已进会话");
        t_eq_int(f.v2, 1, "当前是 v2 会话");
        v1first[0] = total;
        memcpy(v1first + 1, body, 15);
        rc = ble_frag_feed(&f, v1first, sizeof(v1first), CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_NEED_MORE, "降级 v1 首片被接受");
        t_eq_int(f.v2, 0, "协议切回 v1");
        t_eq_int(f.total, total, "total 未串包");
        t_eq_int(code, 0xFF, "降级后无 ACK");
        rc = ble_frag_feed(&f, body + 15, (uint16_t)(total - 15), CAP, &seq, &code);
        t_eq_int(rc, BLE_FRAG_COMPLETE, "降级后收齐");
        t_true(memcmp(f.buf, body, total) == 0, "降级后 body 正确");
    }

    /* 11. 空片/非法参数不崩 */
    {
        ble_frag_t f;
        uint8_t one = 1;
        ble_frag_reset(&f);
        t_eq_int(ble_frag_feed(&f, &one, 0, CAP, &seq, &code), BLE_FRAG_BAD, "空片拒绝");
        t_eq_int(ble_frag_feed(&f, NULL, 1, CAP, &seq, &code), BLE_FRAG_BAD, "NULL 拒绝");
        t_eq_int(ble_frag_feed(&f, &one, 1, 0, &seq, &code), BLE_FRAG_BAD, "cap=0 拒绝");
        t_eq_int(ble_frag_feed(&f, &one, 1, 200, &seq, &code), BLE_FRAG_BAD, "cap 超上限拒绝");
    }

    return t_summary();
}
