/*
 * cred_body —— 凭据体（BLE 0022 写）的纯解析，不依赖 NimBLE / NVS / Wi-Fi。
 *
 * 体格式（v1 与 v2 同构，分片层只负责拼字节，语义在这里）：
 *
 *   SSID \0 PSK [ \0 BASE_URL ]
 *
 * 第三段是**可选**的。老固件按 C 字符串取 PSK，读完第二个 NUL 就停，所以
 * 多出来的第三段会被自然忽略 —— 加这一段不需要给老固件留降级分支。
 *
 * 为什么 base_url 要跟着凭据走：设备把 base_url 存 NVS，NVS 值会**永久覆盖**
 * 编译期默认值，且只有串口 `url` 命令能改。局域网里 Mac 的 DHCP 地址一变，
 * 所有已经烧过的设备就静默失联（心跳不上报 → 云端判离线 → 送图命令永远排队），
 * 屏上和日志里都看不出原因（2026-12-10 真机踩过）。让小程序把它实际在用的
 * 基址随凭据一起写下来，用户重新配一次网就自愈，不必接串口。
 */
#ifndef CRED_BODY_H
#define CRED_BODY_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char *ssid;
    const char *psk;
    /** 可选的接口基址；体里没有第三段或第三段为空时为 NULL */
    const char *base_url;
} cred_body_t;

/**
 * 就地解析：会在 buf[len] 写一个 NUL，调用方必须保证缓冲区多留 1 字节。
 *
 * 返回 false 表示体不合规（没有 NUL 分隔、SSID 为空）。此时 out 不可用。
 * 本函数**不判断** base_url 的合法性（http/https、长度上限由 net_set_base_url 判），
 * 也不判断 SSID/PSK 长度是否合 Wi-Fi 规范 —— 那是协商层的事，这里只做结构切分。
 */
bool cred_body_parse(char *buf, uint16_t len, cred_body_t *out);

#endif /* CRED_BODY_H */
