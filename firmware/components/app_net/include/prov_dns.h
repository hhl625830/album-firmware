/**
 * prov_dns.h — SoftAP 配网阶段的 captive portal DNS 应答构造（纯逻辑）
 *
 * 手机连上配网热点后会探测外网（iOS 的 captive.apple.com、Android 的
 * connectivitycheck.gstatic.com 等）。把所有这些域名都答成热点网关地址，
 * 手机就会判定"需要网页登录"并自动弹出配网页，用户不用手输 192.168.4.1。
 *
 * 本文件只构造回复报文，不碰 socket、不碰 Wi-Fi，host 上可直接穷举畸形输入。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 根据一份 DNS 查询报文构造应答：
 *   - 只接受 QR=0、QDCOUNT==1、QNAME 不含压缩指针的普通查询；
 *   - QTYPE=A(1) 且 QCLASS=IN(1)：回 1 条 A 记录，地址为 gw[4]（TTL 60）；
 *   - 其他 QTYPE（如 AAAA）：回 NOERROR、0 条答案（避免给 IPv6 客户端伪造 A）；
 *   - 任何截断、越界、多问题、压缩指针、输出空间不足一律返回 0（调用方丢弃）。
 *
 * 返回写入 out 的字节数；返回 0 表示不应答。
 */
size_t prov_dns_build_reply(const uint8_t *req, size_t req_len,
                            const uint8_t gw[4],
                            uint8_t *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
