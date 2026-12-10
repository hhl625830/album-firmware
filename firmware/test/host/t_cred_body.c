/**
 * t_cred_body.c — 凭据体切分（SSID\0PSK[\0BASE_URL]）
 *
 * 第三段 base_url 是 2026-12-10 真机踩坑后加的：设备 base_url 存在 NVS，永久覆盖
 * 编译期默认值；Mac 换了 IP 之后设备静默失联（心跳不上报 → 云端判离线 → 送图永远排队）。
 * 让小程序把「实际在用的基址」随凭据写下来，用户重配一次网就自愈。
 *
 * 这里要钉住的错法：
 *   - 老固件那种两段体不能被读成「有 base_url」；
 *   - 尾随空段（`ssid\0psk\0`）不能被当成空 URL 传下去（会把基址设成空串）；
 *   - PSK 里出现第二个 NUL 不是分隔错误，之后就是 base_url；
 *   - 缺分隔符 / 空 SSID 必须判坏，不能拿半截内存去 net_apply_wifi。
 */
#include "t.h"

#include "cred_body.h"

int main(void)
{
    t_begin("cred_body");

    /* 1. 老格式两段：无 base_url */
    {
        char buf[64];
        static const char src[] = "home\0password123";
        const uint16_t n = (uint16_t)(sizeof(src) - 1); /* 内嵌 NUL 也算数据，按数组长度取 */
        memcpy(buf, src, n);
        cred_body_t cb;
        t_true(cred_body_parse(buf, n, &cb), "两段体解析成功");
        t_true(cb.ssid && strcmp(cb.ssid, "home") == 0, "SSID 切对");
        t_true(cb.psk && strcmp(cb.psk, "password123") == 0, "PSK 切对");
        t_true(cb.base_url == NULL, "两段体不得凭空造出 base_url");
    }

    /* 2. 三段：base_url 跟在 PSK 之后 */
    {
        char buf[128];
        static const char src[] = "home\0password123\0http://192.168.1.7:8000";
        const uint16_t n = (uint16_t)(sizeof(src) - 1);
        memcpy(buf, src, n);
        cred_body_t cb;
        t_true(cred_body_parse(buf, n, &cb), "三段体解析成功");
        t_true(cb.psk && strcmp(cb.psk, "password123") == 0, "有第三段时 PSK 不被污染");
        t_true(cb.base_url && strcmp(cb.base_url, "http://192.168.1.7:8000") == 0,
               "base_url 切对");
    }

    /* 3. 尾随空段：不算有 base_url */
    {
        char buf[64];
        static const char src[] = "home\0password123\0";
        const uint16_t n = (uint16_t)(sizeof(src) - 1);
        memcpy(buf, src, n);
        cred_body_t cb;
        t_true(cred_body_parse(buf, n, &cb), "尾随空段解析成功");
        t_true(cb.base_url == NULL, "空第三段必须当没有（否则基址被设成空串）");
    }

    /* 4. 空 PSK + 有 base_url（开放网络不在产品范围，但切分不该错位） */
    {
        char buf[64];
        static const char src[] = "home\0\0http://10.0.0.2:8000";
        const uint16_t n = (uint16_t)(sizeof(src) - 1);
        memcpy(buf, src, n);
        cred_body_t cb;
        t_true(cred_body_parse(buf, n, &cb), "空 PSK 三段体解析成功");
        t_true(cb.psk && cb.psk[0] == '\0', "空 PSK 保持空串");
        t_true(cb.base_url && strcmp(cb.base_url, "http://10.0.0.2:8000") == 0,
               "空 PSK 后仍能切出 base_url");
    }

    /* 5. SSID 里没有 NUL：上游拼错，必须判坏（不能把整段当 SSID 灌进 Wi-Fi） */
    {
        char buf[32];
        memcpy(buf, "homenetwork12345", 16);
        cred_body_t cb;
        t_true(!cred_body_parse(buf, 16, &cb), "缺分隔符判坏");
    }

    /* 6. 空 SSID 判坏 */
    {
        char buf[32];
        static const char src[] = "\0password123";
        memcpy(buf, src, sizeof(src) - 1);
        cred_body_t cb;
        t_true(!cred_body_parse(buf, 12, &cb), "空 SSID 判坏");
    }

    /* 7. 长度为 0 / 空指针不崩 */
    {
        char buf[8] = {0};
        cred_body_t cb;
        t_true(!cred_body_parse(buf, 0, &cb), "len=0 判坏");
        t_true(!cred_body_parse(NULL, 4, &cb), "空指针判坏");
        t_true(!cred_body_parse(buf, 4, NULL), "空输出判坏");
    }

    /* 8. 就地补 NUL：解析后不得越界写（buf 末尾只留 1 字节余量，越界由 ASan 抓） */
    {
        char buf[5 + 1 + 3 + 1]; /* 8 字节体 + 1 字节补 NUL 的位置 */
        static const char src[] = "home\0psk";
        memcpy(buf, src, 8);
        cred_body_t cb;
        t_true(cred_body_parse(buf, 8, &cb), "无余量边界解析成功");
        t_true(buf[8] == '\0', "末字节就地补 NUL");
    }

    return t_summary();
}
