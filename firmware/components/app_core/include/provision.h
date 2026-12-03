/**
 * provision.h — SoftAP 配网表单解析与凭据校验（纯逻辑，host 可单测）
 *
 * 为什么单独一层：配网页收到的是手机浏览器 POST 上来的不可信字节。
 * URL 解码（%XX、'+'）、参数提取、SSID/密码长度校验全是"判断"，
 * 而判断必须能在没有 HTTP 服务器、没有 Wi-Fi 的 host 上跑断言 ——
 * 否则一个 %00 截断或一个超长 SSID 只能等真机配网失败才发现。
 *
 * httpd 回调层只负责：读 body → 调 prov_parse() → 调 net_set_wifi() → 回页面。
 * 任何"这算不算合法凭据"的判断都不写在回调里。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Wi-Fi 凭据长度边界（与 app_net/net_set_wifi 的校验口径一致） */
#define PROV_SSID_MAX   32U
#define PROV_PSK_MAX    63U
#define PROV_PSK_MIN    8U   /* WPA2-PSK 最少 8 位；0 表示开放网络，单独放行 */
#define PROV_CLAIM_CODE_LEN 6U  /* 服务端 claim_codes 一次码：6 位数字 */

typedef struct {
    char ssid[PROV_SSID_MAX + 1];
    char psk[PROV_PSK_MAX + 1];
    /**
     * 可选 claim_code（A08 扫码一次配网+绑定）。缺省/空串 = 原纯配网流程，
     * BLE 通道与 6 位码手输降级照旧可用。仅 6 位 ASCII 数字合法；
     * 非法值整份拒绝（不猜、不修正），避免把半个码送进 claim 链。
     */
    char claim_code[PROV_CLAIM_CODE_LEN + 1];
} prov_creds_t;

/**
 * 解析 urlencoded body，提取 ssid / psk。
 *
 * 规则：
 *   - `ssid=xxx&psk=yyy`，键值都做 URL 解码（%XX 十六进制、'+' → 空格）；
 *   - 缺 ssid 或 ssid 为空 → APP_ERR_INVALID_ARG（没有网络名没意义）；
 *   - psk 缺省或为空 → 开放网络，合法（家里老人热点确实可能不加密）；
 *   - 非空 psk 长度 <8 或 >63 → APP_ERR_INVALID_ARG；
 *   - ssid >32 → APP_ERR_INVALID_ARG；
 *   - 百分号后不足两位十六进制 → APP_ERR_PARSE（畸形编码，不猜）；
 *   - 解码写入超过目标容量 → APP_ERR_PARSE（不截断，截断会连到错误的 Wi-Fi）。
 *
 * 参数顺序无关；未知键忽略；重复键取第一个（无需纠结，浏览器不会重复提交）。
 * claim_code 可选：缺省或空串 = 纯配网；非空必须是 6 位数字，否则 APP_ERR_INVALID_ARG。
 */
app_err_t prov_parse(const char *body, size_t len, prov_creds_t *out);

/**
 * 从 SSID 派生热点名后缀（取 SSID 前 4 个可显示字符的大写十六进制式尾缀太难读，
 * 这里改用直接截断的可读形式）：用于 "相册-XXXX"。
 * 输入是设备 SN（稳定、出厂唯一），输出 4 位大写十六进制，便于用户一眼认出自家设备。
 */
void prov_ap_ssid(const char *sn, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
