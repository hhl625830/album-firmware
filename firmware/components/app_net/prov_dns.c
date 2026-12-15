/**
 * prov_dns.c — 见 prov_dns.h。
 *
 * 输入是手机/浏览器发来的不可信 UDP 字节：所有偏移都必须逐步校验，
 * 不信任 QDCOUNT、QNAME 标签长度与总长度。只用 libc。
 */
#include "prov_dns.h"

#include <stdbool.h>
#include <string.h>

#define DNS_HEADER_LEN   12U
#define DNS_MAX_QNAME    255U
#define DNS_TYPE_A       1U
#define DNS_TYPE_AAAA    28U
#define DNS_CLASS_IN     1U
#define DNS_ANSWER_TTL   60U

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}

size_t prov_dns_build_reply(const uint8_t *req, size_t req_len,
                            const uint8_t gw[4],
                            uint8_t *out, size_t out_cap)
{
    if (req == NULL || gw == NULL || out == NULL || req_len < DNS_HEADER_LEN) {
        return 0;
    }

    /* QR=1 的是应答包，不做反射放大 */
    if ((req[2] & 0x80U) != 0U) {
        return 0;
    }

    const uint16_t qdcount = (uint16_t)(((uint16_t)req[4] << 8) | req[5]);
    if (qdcount != 1U) {
        return 0;
    }

    /* 跳过 QNAME：一串 length-prefixed label，以 0 结尾；拒绝压缩指针 */
    size_t off = DNS_HEADER_LEN;
    size_t name_len = 0U;
    bool done = false;
    while (off < req_len) {
        const uint8_t lab = req[off];
        if ((lab & 0xC0U) != 0U) {
            return 0; /* 查询里出现压缩/保留位，直接丢弃 */
        }
        if (lab == 0U) {
            off++;
            done = true;
            break;
        }
        off++;
        name_len += (size_t)lab + 1U;
        if (name_len > DNS_MAX_QNAME || off + lab > req_len) {
            return 0;
        }
        off += lab;
    }
    if (!done) {
        return 0; /* 没有根标签结尾 */
    }

    /* QTYPE + QCLASS */
    if (off + 4U > req_len) {
        return 0;
    }
    const uint16_t qtype = (uint16_t)(((uint16_t)req[off] << 8) | req[off + 1U]);
    const uint16_t qclass = (uint16_t)(((uint16_t)req[off + 2U] << 8) | req[off + 3U]);
    const size_t question_end = off + 4U;
    const size_t question_len = question_end - DNS_HEADER_LEN;

    const bool answer_a = (qtype == DNS_TYPE_A && qclass == DNS_CLASS_IN);
    const size_t answer_len = answer_a ? 16U : 0U;
    const size_t reply_len = question_end + answer_len;
    if (reply_len > out_cap) {
        return 0;
    }

    /* 头部：保留 ID；QR=1 AA=1，RD 跟随请求；RA=0 RCODE=0 */
    out[0] = req[0];
    out[1] = req[1];
    out[2] = (uint8_t)(0x84U | (req[2] & 0x01U));
    out[3] = 0x00U;
    put_u16(out + 4, 1U);                 /* QDCOUNT */
    put_u16(out + 6, answer_a ? 1U : 0U); /* ANCOUNT */
    put_u16(out + 8, 0U);                 /* NSCOUNT */
    put_u16(out + 10, 0U);                /* ARCOUNT */

    /* 原样回显问题段（含 QNAME/QTYPE/QCLASS） */
    memcpy(out + DNS_HEADER_LEN, req + DNS_HEADER_LEN, question_len);

    if (answer_a) {
        uint8_t *a = out + question_end;
        a[0] = 0xC0U; /* 指向问题段 QNAME 的压缩指针 */
        a[1] = 0x0CU;
        put_u16(a + 2, DNS_TYPE_A);
        put_u16(a + 4, DNS_CLASS_IN);
        a[6] = 0x00U;
        a[7] = 0x00U;
        a[8] = 0x00U;
        a[9] = DNS_ANSWER_TTL;
        put_u16(a + 10, 4U);
        a[12] = gw[0];
        a[13] = gw[1];
        a[14] = gw[2];
        a[15] = gw[3];
    }

    return reply_len;
}
