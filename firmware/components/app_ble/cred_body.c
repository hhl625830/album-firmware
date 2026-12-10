#include "cred_body.h"

#include <string.h>

bool cred_body_parse(char *buf, uint16_t len, cred_body_t *out)
{
    if (buf == NULL || out == NULL || len == 0) {
        return false;
    }
    out->ssid = NULL;
    out->psk = NULL;
    out->base_url = NULL;

    /* 末字节补 NUL：后面全靠 C 字符串定位，不再重复算长度 */
    buf[len] = '\0';

    uint16_t sep1 = 0;
    while (sep1 < len && buf[sep1] != '\0') {
        sep1++;
    }
    /* 没有分隔符 = 上游拼错了（SSID 和 PSK 粘成一段），不是「密码为空」 */
    if (sep1 >= len || sep1 == 0) {
        return false;
    }

    out->ssid = buf;
    out->psk  = buf + sep1 + 1;

    /* PSK 段之后是否还有第三段：找 PSK 自己的 NUL 即可 */
    const uint16_t psk_len = (uint16_t)strlen(out->psk);
    const uint16_t tail = (uint16_t)(sep1 + 1 + psk_len);
    if (tail < len) {
        const char *url = buf + tail + 1;
        if (url[0] != '\0') {
            out->base_url = url;
        }
    }
    return true;
}
