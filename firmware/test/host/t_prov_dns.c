/**
 * t_prov_dns.c — captive portal DNS 应答构造的 host 单测
 *
 * 输入是连上配网热点的手机发来的 UDP 字节（不可信）。这里穷举：
 * A/AAAA 两种查询语义、压缩指针、截断、多问题、超长 QNAME、输出空间不足。
 * 错了的表现是「手机连热点不弹配网页」或「解析器越界」。
 */
#include "t.h"

#include "prov_dns.h"

static size_t make_query(uint8_t *out, size_t cap, uint16_t id, uint16_t flags,
                         const char *name, uint16_t qtype, uint16_t qclass)
{
    if (cap < 12U) {
        return 0;
    }
    memset(out, 0, cap);
    out[0] = (uint8_t)(id >> 8);
    out[1] = (uint8_t)(id & 0xFFU);
    out[2] = (uint8_t)(flags >> 8);
    out[3] = (uint8_t)(flags & 0xFFU);
    out[5] = 1U; /* QDCOUNT = 1 */

    size_t off = 12U;
    const char *p = name;
    while (*p != '\0') {
        const char *dot = p;
        while (*dot != '\0' && *dot != '.') {
            dot++;
        }
        const size_t lab = (size_t)(dot - p);
        if (lab == 0U || lab > 63U || off + 1U + lab >= cap) {
            return 0;
        }
        out[off++] = (uint8_t)lab;
        memcpy(out + off, p, lab);
        off += lab;
        p = (*dot == '.') ? dot + 1 : dot;
    }
    if (off + 1U + 4U > cap) {
        return 0;
    }
    out[off++] = 0U; /* 根标签 */
    out[off++] = (uint8_t)(qtype >> 8);
    out[off++] = (uint8_t)(qtype & 0xFFU);
    out[off++] = (uint8_t)(qclass >> 8);
    out[off++] = (uint8_t)(qclass & 0xFFU);
    return off;
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void test_a_query(void)
{
    const uint8_t gw[4] = {192, 168, 4, 1};
    uint8_t req[128];
    uint8_t out[256];
    const size_t qlen = make_query(req, sizeof(req), 0x1234U, 0x0100U,
                                   "captive.apple.com", 1U, 1U);
    t_true(qlen > 12U, "构造 A 查询样本");

    const size_t rlen = prov_dns_build_reply(req, qlen, gw, out, sizeof(out));
    t_eq_int(rlen, qlen + 16U, "A 查询回 1 条 16 字节答案");

    t_eq_int(be16(out), 0x1234U, "事务 ID 原样返回");
    t_eq_int(out[2], 0x85U, "flags 高字节 = QR|AA|RD");
    t_eq_int(out[3], 0x00U, "flags 低字节 = RCODE 0");
    t_eq_int(be16(out + 4), 1U, "QDCOUNT=1");
    t_eq_int(be16(out + 6), 1U, "ANCOUNT=1");
    t_eq_int(be16(out + 8), 0U, "NSCOUNT=0");
    t_eq_int(be16(out + 10), 0U, "ARCOUNT=0");
    t_true(memcmp(out + 12, req + 12, qlen - 12U) == 0, "问题段原样回显");

    const uint8_t *a = out + qlen;
    t_eq_int(a[0], 0xC0U, "答案名压缩指针高字节");
    t_eq_int(a[1], 0x0CU, "答案名压缩指针指向偏移 12");
    t_eq_int(be16(a + 2), 1U, "答案 TYPE=A");
    t_eq_int(be16(a + 4), 1U, "答案 CLASS=IN");
    t_eq_int(be16(a + 8), 60U, "TTL=60");
    t_eq_int(be16(a + 10), 4U, "RDLENGTH=4");
    t_true(a[12] == 192 && a[13] == 168 && a[14] == 4 && a[15] == 1,
           "答案地址 = 192.168.4.1");
}

static void test_non_a_query(void)
{
    const uint8_t gw[4] = {10, 1, 2, 3};
    uint8_t req[128];
    uint8_t out[256];

    /* AAAA：NOERROR、0 答案，不能把 IPv6 客户端骗到 A 记录上 */
    size_t qlen = make_query(req, sizeof(req), 0xAB01U, 0x0100U,
                             "connectivitycheck.gstatic.com", 28U, 1U);
    size_t rlen = prov_dns_build_reply(req, qlen, gw, out, sizeof(out));
    t_eq_int(rlen, qlen, "AAAA 只回问题段");
    t_eq_int(out[2], 0x85U, "AAAA flags 保留 RD");
    t_eq_int(be16(out + 6), 0U, "AAAA ANCOUNT=0");
    t_true(memcmp(out + 12, req + 12, qlen - 12U) == 0, "AAAA 问题段回显");

    /* 非 IN 类 A 查询不给答案 */
    qlen = make_query(req, sizeof(req), 0xAB02U, 0x0000U, "example.com", 1U, 3U);
    rlen = prov_dns_build_reply(req, qlen, gw, out, sizeof(out));
    t_eq_int(rlen, qlen, "非 IN 类只回问题段");
    t_eq_int(out[2], 0x84U, "请求无 RD 时应答也不置 RD");
    t_eq_int(be16(out + 6), 0U, "非 IN 类 ANCOUNT=0");

    /* 地址按参数写入 */
    qlen = make_query(req, sizeof(req), 0xAB03U, 0x0100U, "a.b.c", 1U, 1U);
    rlen = prov_dns_build_reply(req, qlen, gw, out, sizeof(out));
    t_eq_int(rlen, qlen + 16U, "短域名 A 查询回答案");
    t_true(out[rlen - 4U] == 10 && out[rlen - 3U] == 1 &&
           out[rlen - 2U] == 2 && out[rlen - 1U] == 3,
           "自定义网关地址生效");
}

static void test_capacity_and_root(void)
{
    const uint8_t gw[4] = {192, 168, 4, 1};
    uint8_t req[128];
    uint8_t out[256];
    const size_t qlen = make_query(req, sizeof(req), 0x2222U, 0x0100U,
                                   "hotspot-detect.html", 1U, 1U);

    t_eq_int(prov_dns_build_reply(req, qlen, gw, out, qlen + 16U), qlen + 16U,
             "输出空间刚好够时成功");
    t_eq_int(prov_dns_build_reply(req, qlen, gw, out, qlen + 15U), 0U,
             "输出空间差 1 字节时拒绝");

    /* 根域名 "."（QNAME 只有 0）是合法问题 */
    uint8_t root[32] = {0};
    root[5] = 1U;
    root[12] = 0U;
    root[13] = 0U;
    root[14] = 1U;
    root[15] = 0U;
    root[16] = 1U;
    t_eq_int(prov_dns_build_reply(root, 17U, gw, out, sizeof(out)), 17U + 16U,
             "根域名 A 查询可应答");

    /* 带 EDNS 附加段（ARCOUNT=1 + 尾部 OPT 字节）仍按问题段构造 */
    uint8_t edns[160];
    memcpy(edns, req, qlen);
    edns[11] = 1U; /* ARCOUNT=1 */
    memset(edns + qlen, 0, 11);
    const size_t rlen = prov_dns_build_reply(edns, qlen + 11U, gw, out, sizeof(out));
    t_eq_int(rlen, qlen + 16U, "EDNS 查询忽略尾部附加段");
    t_eq_int(be16(out + 10), 0U, "应答 ARCOUNT=0");
}

static void test_malformed(void)
{
    const uint8_t gw[4] = {192, 168, 4, 1};
    uint8_t req[300];
    uint8_t out[400];
    const size_t qlen = make_query(req, sizeof(req), 0x3333U, 0x0100U,
                                   "captive.apple.com", 1U, 1U);

    t_eq_int(prov_dns_build_reply(NULL, qlen, gw, out, sizeof(out)), 0U, "req=NULL 丢弃");
    t_eq_int(prov_dns_build_reply(req, qlen, NULL, out, sizeof(out)), 0U, "gw=NULL 丢弃");
    t_eq_int(prov_dns_build_reply(req, qlen, gw, NULL, sizeof(out)), 0U, "out=NULL 丢弃");
    t_eq_int(prov_dns_build_reply(req, 11U, gw, out, sizeof(out)), 0U, "不足 12 字节头丢弃");
    t_eq_int(prov_dns_build_reply(req, 12U, gw, out, sizeof(out)), 0U, "只有头部无问题丢弃");

    /* QR=1 的包不能反射放大 */
    uint8_t tmp[300];
    memcpy(tmp, req, qlen);
    tmp[2] |= 0x80U;
    t_eq_int(prov_dns_build_reply(tmp, qlen, gw, out, sizeof(out)), 0U, "QR=1 丢弃");

    /* QDCOUNT != 1 */
    memcpy(tmp, req, qlen);
    tmp[5] = 0U;
    t_eq_int(prov_dns_build_reply(tmp, qlen, gw, out, sizeof(out)), 0U, "QDCOUNT=0 丢弃");

    memcpy(tmp, req, qlen);
    tmp[4] = 0U;
    tmp[5] = 2U;
    t_eq_int(prov_dns_build_reply(tmp, qlen, gw, out, sizeof(out)), 0U, "QDCOUNT=2 丢弃");

    /* 压缩指针出现在 QNAME */
    uint8_t ptr[32] = {0};
    ptr[5] = 1U;
    ptr[12] = 0xC0U;
    ptr[13] = 0x0CU;
    ptr[14] = 0U;
    ptr[15] = 1U;
    ptr[16] = 0U;
    ptr[17] = 1U;
    t_eq_int(prov_dns_build_reply(ptr, 18U, gw, out, sizeof(out)), 0U,
             "QNAME 压缩指针丢弃");

    /* 保留 label 位 0x40 */
    uint8_t rsv[32] = {0};
    rsv[5] = 1U;
    rsv[12] = 0x40U;
    rsv[13] = 0U;
    rsv[14] = 0U;
    rsv[15] = 1U;
    rsv[16] = 0U;
    rsv[17] = 1U;
    t_eq_int(prov_dns_build_reply(rsv, 18U, gw, out, sizeof(out)), 0U,
             "保留 label 位丢弃");

    /* 标签长度超出剩余报文 */
    uint8_t cut[20] = {0};
    cut[5] = 1U;
    cut[12] = 10U;
    cut[13] = 'a';
    cut[14] = 'b';
    t_eq_int(prov_dns_build_reply(cut, 15U, gw, out, sizeof(out)), 0U,
             "QNAME 标签截断丢弃");

    /* 没有根标签结尾 */
    uint8_t no_root[20] = {0};
    no_root[5] = 1U;
    no_root[12] = 1U;
    no_root[13] = 'a';
    t_eq_int(prov_dns_build_reply(no_root, 14U, gw, out, sizeof(out)), 0U,
             "QNAME 无根标签丢弃");

    /* 缺少 QTYPE/QCLASS */
    t_eq_int(prov_dns_build_reply(req, qlen - 1U, gw, out, sizeof(out)), 0U,
             "QCLASS 截断丢弃");
    t_eq_int(prov_dns_build_reply(req, qlen - 4U, gw, out, sizeof(out)), 0U,
             "缺 QTYPE/QCLASS 丢弃");

    /* QNAME 超 255 字节：4 个 63 字节标签 = (63+1)*4 = 256 */
    uint8_t longq[300] = {0};
    longq[5] = 1U;
    size_t off = 12U;
    for (int i = 0; i < 4; i++) {
        longq[off++] = 63U;
        memset(longq + off, 'a', 63);
        off += 63U;
    }
    longq[off++] = 0U;
    longq[off++] = 0U;
    longq[off++] = 1U;
    longq[off++] = 0U;
    longq[off++] = 1U;
    t_eq_int(prov_dns_build_reply(longq, off, gw, out, sizeof(out)), 0U,
             "QNAME 超过 255 字节丢弃");

    /* 单标签 63 字节合法边界 */
    uint8_t maxq[128] = {0};
    maxq[5] = 1U;
    size_t moff = 12U;
    maxq[moff++] = 63U;
    memset(maxq + moff, 'b', 63);
    moff += 63U;
    maxq[moff++] = 0U;
    maxq[moff++] = 0U;
    maxq[moff++] = 1U;
    maxq[moff++] = 0U;
    maxq[moff++] = 1U;
    t_eq_int(prov_dns_build_reply(maxq, moff, gw, out, sizeof(out)),
             moff + 16U, "单标签 63 字节边界接受");
}

int main(void)
{
    t_begin("prov_dns captive portal 应答");
    test_a_query();
    test_non_a_query();
    test_capacity_and_root();
    test_malformed();
    return t_summary();
}
