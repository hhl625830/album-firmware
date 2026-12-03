/**
 * provision.c — 见 provision.h。纯 libc，不依赖 ESP-IDF。
 */

#include "provision.h"

#include <string.h>

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/**
 * URL 解码一段 [cur, end) 到 dst（容量 cap，含 NUL）。
 * 返回 0 成功，-1 畸形 %XX，-2 溢出。
 */
static int url_decode(const char *cur, const char *end, char *dst, size_t cap)
{
    size_t w = 0;
    while (cur < end) {
        char c = *cur++;
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            if (end - cur < 2) {
                return -1;
            }
            const int hi = hex_val(cur[0]);
            const int lo = hex_val(cur[1]);
            if (hi < 0 || lo < 0) {
                return -1;
            }
            c = (char)((hi << 4) | lo);
            cur += 2;
        }
        if (w + 1 >= cap) { /* 留 1 字节给 NUL */
            return -2;
        }
        dst[w++] = c;
    }
    dst[w] = '\0';
    return 0;
}

/**
 * 在 body 里找键 key，返回其后 '=' 到下一个 '&' 的区间。
 * 找不到返回 false。用长度比较而非 strstr，避免 body 里嵌 NUL 越界读。
 */
static bool find_value(const char *body, size_t len, const char *key,
                       const char **out_cur, const char **out_end)
{
    const size_t klen = strlen(key);
    size_t i = 0;
    while (i < len) {
        /* 一个参数从 i 开始，到 '&' 或结尾 */
        size_t j = i;
        while (j < len && body[j] != '&') {
            j++;
        }
        const size_t seg = j - i;
        if (seg > klen && body[i + klen] == '=' && memcmp(body + i, key, klen) == 0) {
            *out_cur = body + i + klen + 1;
            *out_end = body + j;
            return true;
        }
        i = j + 1; /* 跳过 '&' */
    }
    return false;
}

app_err_t prov_parse(const char *body, size_t len, prov_creds_t *out)
{
    if (body == NULL || out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    out->ssid[0] = '\0';
    out->psk[0] = '\0';
    out->claim_code[0] = '\0';

    const char *scur, *send;
    if (!find_value(body, len, "ssid", &scur, &send)) {
        return APP_ERR_INVALID_ARG;
    }
    const int sr = url_decode(scur, send, out->ssid, sizeof(out->ssid));
    if (sr == -1) {
        return APP_ERR_PARSE;
    }
    if (sr == -2) {
        return APP_ERR_INVALID_ARG; /* SSID 超 32：明确的长度错误 */
    }
    if (out->ssid[0] == '\0') {
        return APP_ERR_INVALID_ARG;
    }

    const char *pcur, *pend;
    if (find_value(body, len, "psk", &pcur, &pend)) {
        /* 密码缓冲区比校验上限多 1，用 PROV_PSK_MAX+1 作 cap，
         * 使得"正好 63 字节"能装下；第 64 字节才会触发 -2。 */
        const int pr = url_decode(pcur, pend, out->psk, PROV_PSK_MAX + 1);
        if (pr == -1) {
            return APP_ERR_PARSE;
        }
        if (pr == -2) {
            return APP_ERR_INVALID_ARG;
        }
        const size_t plen = strlen(out->psk);
        if (plen != 0 && (plen < PROV_PSK_MIN || plen > PROV_PSK_MAX)) {
            return APP_ERR_INVALID_ARG;
        }
    }

    /* claim_code 是可选字段：缺省 / 空串保持原纯配网语义；
     * 非空必须是恰好 6 位 ASCII 数字（与 pair_flow 的口径一致）。 */
    const char *ccur, *cend;
    if (find_value(body, len, "claim_code", &ccur, &cend)) {
        const int cr = url_decode(ccur, cend, out->claim_code, PROV_CLAIM_CODE_LEN + 1U);
        if (cr == -1) {
            return APP_ERR_PARSE;
        }
        if (cr == -2) {
            return APP_ERR_INVALID_ARG; /* 超 6 位 */
        }
        const size_t clen = strlen(out->claim_code);
        if (clen != 0U && clen != PROV_CLAIM_CODE_LEN) {
            return APP_ERR_INVALID_ARG;
        }
        for (size_t i = 0; i < clen; i++) {
            if (out->claim_code[i] < '0' || out->claim_code[i] > '9') {
                out->claim_code[0] = '\0';
                return APP_ERR_INVALID_ARG;
            }
        }
    }
    return APP_OK;
}

void prov_ap_ssid(const char *sn, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return;
    }
    /* SN 是 24 字符十六进制串（出厂 MAC 派生）。取末 4 位：同一批次前缀相同、
     * 末位不同，用户更容易认出自家那台。不足 4 位就整个抄过去。 */
    size_t n = (sn != NULL) ? strlen(sn) : 0;
    const size_t tail = (n > 4) ? 4 : n;
    const char *src = (sn != NULL) ? (sn + n - tail) : "";
    size_t w = 0;
    for (size_t i = 0; i < tail && w + 1 < out_cap; i++) {
        char c = src[i];
        if (c >= 'a' && c <= 'f') {
            c = (char)(c - 'a' + 'A');
        }
        out[w++] = c;
    }
    out[w < out_cap ? w : out_cap - 1] = '\0';
}
