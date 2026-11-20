/**
 * app_search.c — 候选列表载荷解析（纯逻辑，无 ESP-IDF 依赖）
 *
 * 与 app_json.c 同类：吃不可信网络字节，只允许 libc。
 * 校验只有位置、没有「修复」——任何可疑就整条拒绝，理由见头文件。
 */
#include "app_search.h"

#include <string.h>

bool app_search_id_valid(const char *id)
{
    if (id == NULL) {
        return false;
    }

    bool all_zero = true;
    for (size_t i = 0; i < APP_SEARCH_ID_LEN; i++) {
        const char c = id[i];
        const bool hex = (c >= '0' && c <= '9') ||
                         (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (!hex && c != '-') {
            return false;
        }
        /* '-' 不参与"是否全 0"的判断，否则带分隔符的 uuid 永远算含非零字符 */
        if (c != '-' && c != '0') {
            all_zero = false;
        }
    }
    /* 全 '0' 的 id 不是合法资产：出现在列表里说明上行给了占位值，
     * 放进去会让设备去请求一张永远不存在的图 */
    return !all_zero;
}

app_err_t app_search_parse(const uint8_t *buf, size_t len, app_search_result_t *out)
{
    if (buf == NULL || out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    /* 先整体清零：count 之外的槽不许留着上一次的 id，否则读者按槽遍历会拿到脏数据 */
    memset(out, 0, sizeof(*out));

    if (len < 1U) {
        return APP_ERR_INVALID_ARG;
    }

    const uint8_t count = buf[0];
    if (count > APP_SEARCH_MAX) {
        return APP_ERR_INVALID_ARG;
    }
    if (len < APP_SEARCH_BYTES(count)) {
        return APP_ERR_INVALID_ARG;
    }

    for (uint8_t i = 0; i < count; i++) {
        char *dst = out->asset_id[i];
        memcpy(dst, buf + 1U + (size_t)i * APP_SEARCH_ID_LEN, APP_SEARCH_ID_LEN);
        dst[APP_SEARCH_ID_LEN] = '\0';

        if (!app_search_id_valid(dst)) {
            memset(out, 0, sizeof(*out));
            return APP_ERR_INVALID_ARG;
        }
        /* 去重不做，重复即拒绝：列表错位比空列表更糟 */
        for (uint8_t j = 0; j < i; j++) {
            if (memcmp(out->asset_id[j], dst, APP_SEARCH_ID_LEN) == 0) {
                memset(out, 0, sizeof(*out));
                return APP_ERR_INVALID_ARG;
            }
        }
    }

    out->count = count;

    /* 尾部 flags：只有「确实多带了 1 字节」才读。老载荷（正好 APP_SEARCH_BYTES(count)
     * 长度）一律 flags=0 —— 这正是双向兼容的那一半：新固件读老固件生产的载荷。 */
    if (len >= APP_SEARCH_FLAGS_OFF(count) + 1U) {
        out->flags = buf[APP_SEARCH_FLAGS_OFF(count)];
    }
    return APP_OK;
}

bool app_search_is_degraded(const uint8_t *buf, size_t len)
{
    if (buf == NULL || len < 1U) {
        return false;
    }
    const uint8_t count = buf[0];
    if (count > APP_SEARCH_MAX) {
        return false;
    }
    if (len < APP_SEARCH_FLAGS_OFF(count) + 1U) {
        return false; /* 没有尾部字节 = 老载荷 = 不降级 */
    }
    return (buf[APP_SEARCH_FLAGS_OFF(count)] & APP_SEARCH_FLAG_DEGRADED) != 0U;
}
