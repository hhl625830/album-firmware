/**
 * ota_manifest.c — 清单解析与校验（见 ota_manifest.h 的拒绝理由清单）
 */
#include "ota_manifest.h"

#include <stdio.h>
#include <string.h>

#include "app_json.h"

static bool is_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static char to_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/** https:// 前缀，大小写不敏感（RFC 3986 里 scheme 不区分大小写） */
static bool has_https_prefix(const char *s, size_t n)
{
    static const char k[] = "https://";
    if (n <= sizeof(k) - 1U) {
        return false;
    }
    for (size_t i = 0; i < sizeof(k) - 1U; i++) {
        if (to_lower(s[i]) != k[i]) {
            return false;
        }
    }
    return true;
}

/** URL 里不允许出现的字节：空白、控制字符（含被反转义出来的 NUL）、引号 */
static bool url_byte_ok(unsigned char c)
{
    if (c <= 0x20U || c == 0x7FU) {
        return false;
    }
    if (c == '"' || c == '\'' || c == '<' || c == '>' || c == '\\') {
        return false;
    }
    return true;
}

app_err_t ota_manifest_parse(const char *json, size_t len, ota_manifest_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (json == NULL || len == 0U) {
        return APP_ERR_PARSE;
    }

    ota_manifest_t m;
    memset(&m, 0, sizeof(m));

    /* ---- version_code：唯一的大小判据 ---- */
    uint64_t code = 0;
    app_err_t err = app_json_get_u64(json, len, "version_code", &code);
    if (err != APP_OK) {
        return err;
    }
    if (code == 0U || code > 0xFFFFFFFFULL) {
        return APP_ERR_PARSE;
    }
    m.version_code = (uint32_t)code;

    /* ---- size ---- */
    uint64_t size = 0;
    err = app_json_get_u64(json, len, "size", &size);
    if (err != APP_OK) {
        return err;
    }
    if (size == 0U || size > (uint64_t)OTA_IMAGE_HARD_MAX) {
        return APP_ERR_PARSE;
    }
    m.size = (uint32_t)size;

    /* ---- sha256：必须正好 64 位 hex，就地归一小写 ---- */
    char sha[OTA_SHA256_HEX + 8];
    size_t sha_len = 0;
    err = app_json_get_str(json, len, "sha256", sha, sizeof(sha), &sha_len);
    if (err != APP_OK) {
        return err;
    }
    if (sha_len != OTA_SHA256_HEX) {
        return APP_ERR_PARSE;
    }
    for (size_t i = 0; i < OTA_SHA256_HEX; i++) {
        if (!is_hex(sha[i])) {
            return APP_ERR_PARSE;
        }
        m.sha256[i] = to_lower(sha[i]);
    }
    m.sha256[OTA_SHA256_HEX] = '\0';

    /* ---- url：必须 https，且不含能破坏请求行的字节 ---- */
    char url[OTA_URL_MAX + 16];
    size_t url_len = 0;
    err = app_json_get_str(json, len, "url", url, sizeof(url), &url_len);
    if (err != APP_OK) {
        return err;
    }
    if (url_len == 0U || url_len >= sizeof(m.url)) {
        return APP_ERR_PARSE;
    }
    if (!has_https_prefix(url, url_len)) {
        return APP_ERR_PARSE;
    }
    for (size_t i = 0; i < url_len; i++) {
        if (!url_byte_ok((unsigned char)url[i])) {
            return APP_ERR_PARSE;
        }
    }
    memcpy(m.url, url, url_len);

    /* ---- version：展示用，缺失或超长都退化成 build-<code>，不阻断升级 ---- */
    char ver[OTA_VERSION_MAX + 8];
    size_t ver_len = 0;
    if (app_json_get_str(json, len, "version", ver, sizeof(ver), &ver_len) == APP_OK &&
        ver_len > 0U && ver_len < sizeof(m.version)) {
        memcpy(m.version, ver, ver_len);
    } else {
        snprintf(m.version, sizeof(m.version), "build-%lu", (unsigned long)m.version_code);
    }

    *out = m;
    return APP_OK;
}

bool ota_sha256_equal(const char *a, const char *b){
    if (a == NULL || b == NULL) {
        return false;
    }
    for (size_t i = 0; i < OTA_SHA256_HEX; i++) {
        const char ca = a[i];
        const char cb = b[i];
        /* 任一串提前结束：长度不足，直接不等（不做部分比较） */
        if (ca == '\0' || cb == '\0') {
            return false;
        }
        if (to_lower(ca) != to_lower(cb)) {
            return false;
        }
    }
    /* 到这里两个串都至少 64 位；必须同时结束，否则是 "64 位前缀 + 垃圾" */
    return a[OTA_SHA256_HEX] == '\0' && b[OTA_SHA256_HEX] == '\0';
}

uint32_t ota_version_code_from_str(const char *ver)
{
    if (ver == NULL) {
        return 0U;
    }
    uint32_t part[3] = { 0U, 0U, 0U };
    int      idx = 0;
    bool     any = false;

    for (const char *p = ver; *p != '\0' && idx < 3; p++) {
        const char c = *p;
        if (c >= '0' && c <= '9') {
            if (part[idx] > 9U) {
                return 0U; /* 某一段超过两位（>99）：不是我们认识的版本号 */
            }
            part[idx] = part[idx] * 10U + (uint32_t)(c - '0');
            any = true;
        } else if (c == '.') {
            if (!any) {
                return 0U; /* 以点开头 */
            }
            idx++;
            any = false;
        } else if (c == 'v' || c == 'V' || c == ' ') {
            continue; /* 允许 "v1.4.2" */
        } else {
            break; /* 后缀（-rc1 / -dirty）不影响主版本比较 */
        }
    }
    if (!any && idx == 0) {
        return 0U;
    }
    return part[0] * 10000U + part[1] * 100U + part[2];
}
