/**
 * app_json.c — 零分配 JSON 取值器（见 app_json.h 的取舍说明）
 *
 * 实现要点：
 *   - 全程迭代，无递归：容器靠深度计数跳过，栈用量与嵌套层数无关；
 *   - 无 malloc / 无静态缓冲：只在入参缓冲里返回切片；
 *   - 只做定位，不做校验：不检查重复键、不检查类型是否"合理"（由调用方判）。
 *
 * 本文件不包含任何 ESP-IDF 头文件（host 单测直接编译）。
 */
#include "app_json.h"

#include <string.h>

static bool is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static const char *skip_ws(const char *p, const char *end)
{
    while (p < end && is_ws(*p)) {
        p++;
    }
    return p;
}

static const char *trim_end(const char *begin, const char *end)
{
    while (end > begin && is_ws(end[-1])) {
        end--;
    }
    return end;
}

/** p 指向开引号，返回闭合引号之后；字符串未闭合返回 NULL */
static const char *skip_string(const char *p, const char *end)
{
    if (p >= end || *p != '"') {
        return NULL;
    }
    p++;
    while (p < end) {
        const unsigned char c = (unsigned char)*p;
        if (c == '\\') {
            if (end - p < 2) { /* 转义符后面必须还有字节 */
                return NULL;
            }
            p += 2;
            continue;
        }
        if (c == '"') {
            return p + 1;
        }
        p++;
    }
    return NULL;
}

/** 跳过任意一个值，返回其末尾之后；非法返回 NULL。深度计数代替递归 */
static const char *skip_value(const char *p, const char *end)
{
    uint32_t depth = 0;

    for (; p < end;) {
        const char c = *p;

        if (c == '"') {
            p = skip_string(p, end);
            if (p == NULL) {
                return NULL;
            }
            continue;
        }
        if (c == '{' || c == '[') {
            if (depth == UINT32_MAX) {
                return NULL;
            }
            depth++;
            p++;
            continue;
        }
        if (c == '}' || c == ']') {
            if (depth == 0) {
                return p; /* 属于外层容器，本值到此为止 */
            }
            depth--;
            p++;
            if (depth == 0) {
                return p;
            }
            continue;
        }
        if (depth == 0 && (c == ',' || c == ':')) {
            return p;
        }
        p++;
    }

    return (depth == 0) ? p : NULL;
}

/** 在对象里找成员，命中时返回其值切片 */
static app_err_t member_span(const char *obj, const char *end, const char *key, size_t klen,
                             app_json_span_t *out)
{
    if (obj >= end || *obj != '{') {
        return APP_ERR_PARSE;
    }

    const char *p = obj + 1;
    for (;;) {
        p = skip_ws(p, end);
        if (p >= end) {
            return APP_ERR_PARSE;
        }
        if (*p == '}') {
            return APP_ERR_NOT_FOUND;
        }
        if (*p != '"') {
            return APP_ERR_PARSE;
        }

        const char *kbegin = p + 1;
        const char *kafter = skip_string(p, end);
        if (kafter == NULL) {
            return APP_ERR_PARSE;
        }
        const char *kend = kafter - 1;

        p = skip_ws(kafter, end);
        if (p >= end || *p != ':') {
            return APP_ERR_PARSE;
        }
        p = skip_ws(p + 1, end);
        if (p >= end) {
            return APP_ERR_PARSE;
        }

        const char *vbegin = p;
        const char *vafter = skip_value(p, end);
        if (vafter == NULL) {
            return APP_ERR_PARSE;
        }
        /* 空值（如 {"a":} ）必须当场判错：否则会返回一个长度为 0 的"成功"切片，
         * 让调用方拿着空指针当有效值用 */
        if (vafter <= vbegin) {
            return APP_ERR_PARSE;
        }

        if ((size_t)(kend - kbegin) == klen && memcmp(kbegin, key, klen) == 0) {
            out->begin = vbegin;
            out->end = trim_end(vbegin, vafter);
            return APP_OK;
        }

        p = skip_ws(vafter, end);
        if (p < end && *p == ',') {
            p++;
            continue;
        }
        if (p < end && *p == '}') {
            return APP_ERR_NOT_FOUND;
        }
        return APP_ERR_PARSE;
    }
}

static app_err_t array_index(const app_json_span_t *arr, size_t idx, app_json_span_t *out)
{
    if (arr->begin >= arr->end || *arr->begin != '[') {
        return APP_ERR_PARSE;
    }

    const char *p = arr->begin + 1;
    size_t i = 0;
    for (;;) {
        p = skip_ws(p, arr->end);
        if (p >= arr->end) {
            return APP_ERR_PARSE;
        }
        if (*p == ']') {
            return APP_ERR_NOT_FOUND;
        }

        const char *vbegin = p;
        const char *vafter = skip_value(p, arr->end);
        if (vafter == NULL || vafter <= vbegin) {
            return APP_ERR_PARSE; /* 含 [,] 这类空元素 */
        }
        if (i == idx) {
            out->begin = vbegin;
            out->end = trim_end(vbegin, vafter);
            return APP_OK;
        }

        p = skip_ws(vafter, arr->end);
        if (p < arr->end && *p == ',') {
            p++;
            i++;
            continue;
        }
        if (p < arr->end && *p == ']') {
            return APP_ERR_NOT_FOUND;
        }
        return APP_ERR_PARSE;
    }
}

app_err_t app_json_find(const char *json, size_t len, const char *path, app_json_span_t *out)
{
    if (json == NULL || out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    const char *end = json + len;
    app_json_span_t cur;
    cur.begin = skip_ws(json, end);
    if (cur.begin >= end) {
        return APP_ERR_PARSE;
    }
    const char *root_end = skip_value(cur.begin, end);
    if (root_end == NULL) {
        return APP_ERR_PARSE;
    }
    cur.end = trim_end(cur.begin, root_end);

    if (path == NULL || path[0] == '\0') {
        *out = cur;
        return APP_OK;
    }

    const char *q = path;
    while (*q != '\0') {
        if (*q == '.') {
            q++;
            continue;
        }

        app_err_t err;
        if (*q == '[') {
            q++;
            if (*q < '0' || *q > '9') {
                return APP_ERR_INVALID_ARG;
            }
            size_t idx = 0;
            while (*q >= '0' && *q <= '9') {
                const size_t digit = (size_t)(*q - '0');
                if (idx > (SIZE_MAX - digit) / 10) {
                    return APP_ERR_INVALID_ARG;
                }
                idx = idx * 10 + digit;
                q++;
            }
            if (*q != ']') {
                return APP_ERR_INVALID_ARG;
            }
            q++;
            err = array_index(&cur, idx, &cur);
        } else {
            const char *k = q;
            while (*q != '\0' && *q != '.' && *q != '[') {
                q++;
            }
            err = member_span(cur.begin, cur.end, k, (size_t)(q - k), &cur);
        }

        if (err != APP_OK) {
            return err;
        }
    }

    *out = cur;
    return APP_OK;
}

static int hex4(const char *p, uint32_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        const char c = p[i];
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a') + 10U;
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A') + 10U;
        } else {
            return -1;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return 0;
}

/** 码点 → UTF-8，返回字节数；代理区/越界返回 0（非法） */
static size_t utf8_encode(uint32_t cp, uint8_t out[4])
{
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
    }
    if (cp < 0x80) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (uint8_t)(0xC0 | (cp >> 6));
        out[1] = (uint8_t)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (uint8_t)(0xE0 | (cp >> 12));
        out[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | (cp >> 18));
    out[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}

static app_err_t unescape_into(const app_json_span_t *s, char *out, size_t cap, size_t *out_len)
{
    if (cap == 0) {
        return APP_ERR_INVALID_ARG;
    }
    if (s->begin >= s->end || *s->begin != '"' || s->end[-1] != '"' || (size_t)(s->end - s->begin) < 2U) {
        return APP_ERR_PARSE;
    }

    const char *p = s->begin + 1;
    const char *e = s->end - 1;
    size_t n = 0;
    bool truncated = false;

    while (p < e) {
        uint8_t tmp[4];
        size_t tlen = 0;

        if (*p == '\\') {
            p++;
            if (p >= e) {
                return APP_ERR_PARSE;
            }
            const char c = *p++;
            switch (c) {
            case '"':  tmp[0] = '"';  tlen = 1; break;
            case '\\': tmp[0] = '\\'; tlen = 1; break;
            case '/':  tmp[0] = '/';  tlen = 1; break;
            case 'b':  tmp[0] = '\b'; tlen = 1; break;
            case 'f':  tmp[0] = '\f'; tlen = 1; break;
            case 'n':  tmp[0] = '\n'; tlen = 1; break;
            case 'r':  tmp[0] = '\r'; tlen = 1; break;
            case 't':  tmp[0] = '\t'; tlen = 1; break;
            case 'u': {
                uint32_t cp;
                if (e - p < 4 || hex4(p, &cp) != 0) {
                    return APP_ERR_PARSE;
                }
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) { /* 高代理：必须紧跟低代理 */
                    if (e - p < 6 || p[0] != '\\' || p[1] != 'u') {
                        return APP_ERR_PARSE;
                    }
                    uint32_t lo;
                    if (hex4(p + 2, &lo) != 0 || lo < 0xDC00 || lo > 0xDFFF) {
                        return APP_ERR_PARSE;
                    }
                    p += 6;
                    cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
                }
                tlen = utf8_encode(cp, tmp);
                if (tlen == 0) {
                    return APP_ERR_PARSE;
                }
                break;
            }
            default:
                return APP_ERR_PARSE;
            }
        } else {
            tmp[0] = (uint8_t)*p++;
            tlen = 1;
        }

        for (size_t i = 0; i < tlen; i++) {
            if (n + 1U < cap) {
                out[n++] = (char)tmp[i];
            } else {
                truncated = true;
            }
        }
    }

    out[n] = '\0';
    if (out_len != NULL) {
        *out_len = n;
    }
    return truncated ? APP_ERR_NO_MEM : APP_OK;
}

app_err_t app_json_get_str(const char *json, size_t len, const char *path,
                           char *out, size_t cap, size_t *inout_len)
{
    if (out == NULL || cap == 0) {
        return APP_ERR_INVALID_ARG;
    }
    app_json_span_t span;
    const app_err_t err = app_json_find(json, len, path, &span);
    if (err != APP_OK) {
        return err;
    }
    const app_err_t rc = unescape_into(&span, out, cap, inout_len);
    if (rc == APP_ERR_PARSE) {
        out[0] = '\0';
        if (inout_len != NULL) {
            *inout_len = 0;
        }
    }
    return rc;
}

app_err_t app_json_get_u64(const char *json, size_t len, const char *path, uint64_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    app_json_span_t span;
    app_err_t err = app_json_find(json, len, path, &span);
    if (err != APP_OK) {
        return err;
    }

    const char *p = span.begin;
    if (p >= span.end || *p < '0' || *p > '9') {
        return APP_ERR_PARSE; /* 负数、小数、字面量一律拒绝：调用方不该猜 */
    }

    uint64_t v = 0;
    while (p < span.end) {
        if (*p < '0' || *p > '9') {
            return APP_ERR_PARSE;
        }
        const uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10U) {
            return APP_ERR_PARSE;
        }
        v = v * 10U + d;
        p++;
    }

    *out = v;
    return APP_OK;
}

app_err_t app_json_get_bool(const char *json, size_t len, const char *path, bool *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    app_json_span_t span;
    const app_err_t err = app_json_find(json, len, path, &span);
    if (err != APP_OK) {
        return err;
    }

    const size_t n = (size_t)(span.end - span.begin);
    if (n == 4 && memcmp(span.begin, "true", 4) == 0) {
        *out = true;
        return APP_OK;
    }
    if (n == 5 && memcmp(span.begin, "false", 5) == 0) {
        *out = false;
        return APP_OK;
    }
    return APP_ERR_PARSE;
}

app_err_t app_json_array_len(const char *json, size_t len, const char *path, size_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    app_json_span_t arr;
    app_err_t err = app_json_find(json, len, path, &arr);
    if (err != APP_OK) {
        return err;
    }
    if (arr.begin >= arr.end || *arr.begin != '[') {
        return APP_ERR_PARSE;
    }

    const char *p = arr.begin + 1;
    size_t n = 0;
    for (;;) {
        p = skip_ws(p, arr.end);
        if (p >= arr.end) {
            return APP_ERR_PARSE;
        }
        if (*p == ']') {
            *out = n;
            return APP_OK;
        }
        const char *vafter = skip_value(p, arr.end);
        if (vafter == NULL) {
            return APP_ERR_PARSE;
        }
        n++;
        p = skip_ws(vafter, arr.end);
        if (p < arr.end && *p == ',') {
            p++;
            continue;
        }
        if (p < arr.end && *p == ']') {
            *out = n;
            return APP_OK;
        }
        return APP_ERR_PARSE;
    }
}

app_err_t app_json_array_at(const char *json, size_t len, const char *path, size_t idx,
                            app_json_span_t *out)
{
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    app_json_span_t arr;
    const app_err_t err = app_json_find(json, len, path, &arr);
    if (err != APP_OK) {
        return err;
    }
    return array_index(&arr, idx, out);
}

bool app_json_span_equals(const app_json_span_t *span, const char *literal)
{
    if (span == NULL || literal == NULL) {
        return false;
    }

    const char *b = span->begin;
    const char *e = span->end;
    if (e > b + 1 && *b == '"' && e[-1] == '"') {
        b++;
        e--;
    }

    const size_t n = (size_t)(e - b);
    return strlen(literal) == n && memcmp(b, literal, n) == 0;
}
