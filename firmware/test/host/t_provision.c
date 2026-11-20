/**
 * t_provision.c — SoftAP 配网表单解析的 host 单测
 *
 * 这些输入全部来自手机浏览器的不可信 POST 字节。畸形 %XX、超长字段、
 * 内嵌 NUL 只有两条路：在这里当场验出来，或者到现场变成"点了提交没反应"。
 */
#include "t.h"

#include "provision.h"

static void parse(const char *s)
{
    prov_creds_t c;
    (void)prov_parse(s, strlen(s), &c);
}

int main(void)
{
    prov_creds_t c;
    app_err_t r;

    t_begin("provision 表单解析");

    /* --- 正常路径 --- */
    r = prov_parse("ssid=TP-LINK_5957&psk=AZ15557103303", 36, &c);
    t_eq_int(r, APP_OK, "正常解析返回 OK");
    t_eq_str(c.ssid, "TP-LINK_5957", "SSID 提取");
    t_eq_str(c.psk, "AZ15557103303", "密码提取");

    /* 参数顺序颠倒：浏览器不保证字段顺序 */
    r = prov_parse("psk=12345678&ssid=Home", 22, &c);
    t_eq_int(r, APP_OK, "反序解析 OK");
    t_eq_str(c.ssid, "Home", "反序 SSID");
    t_eq_str(c.psk, "12345678", "反序密码");

    /* 开放网络：不带 psk 或 psk 为空 */
    r = prov_parse("ssid=OpenNet", 12, &c);
    t_eq_int(r, APP_OK, "无 psk=开放网络 OK");
    t_eq_str(c.psk, "", "开放网络密码空串");

    r = prov_parse("ssid=OpenNet&psk=", 16, &c);
    t_eq_int(r, APP_OK, "psk 空值=开放网络 OK");

    /* --- URL 解码 --- */
    r = prov_parse("ssid=My+Home&psk=abcd+efgh", 26, &c);
    t_eq_str(c.ssid, "My Home", "'+' 解码为空格");
    t_eq_str(c.psk, "abcd efgh", "密码里的 '+' 也解码");

    /* %XX：空格 %20、百分号本身 %25、UTF-8 中文字节 */
    r = prov_parse("ssid=My%20Home%25&psk=12345678", 30, &c);
    t_eq_str(c.ssid, "My Home%", "%20/%25 解码");
    r = prov_parse("ssid=%E6%B5%B7%E8%BE%B9&psk=12345678", 36, &c);
    t_eq_str(c.ssid, "\xE6\xB5\xB7\xE8\xBE\xB9", "UTF-8 中文按字节解码");

    /* 小写十六进制也要认 */
    r = prov_parse("ssid=a%2fb&psk=12345678", 23, &c);
    t_eq_str(c.ssid, "a/b", "小写 %2f 解码");

    /* 未知键忽略，不影响已知键 */
    r = prov_parse("foo=bar&ssid=Home&x=1&psk=12345678", 35, &c);
    t_eq_int(r, APP_OK, "含未知键 OK");
    t_eq_str(c.ssid, "Home", "未知键不干扰 SSID");

    /* --- 非法输入 --- */
    r = prov_parse("psk=12345678", 12, &c);
    t_eq_int(r, APP_ERR_INVALID_ARG, "缺 ssid 拒绝");

    r = prov_parse("ssid=&psk=12345678", 18, &c);
    t_eq_int(r, APP_ERR_INVALID_ARG, "空 ssid 拒绝");

    r = prov_parse("ssid=Home&psk=1234567", 21, &c);
    t_eq_int(r, APP_ERR_INVALID_ARG, "密码 7 位拒绝");

    r = prov_parse("ssid=Home&psk=", 14, &c);
    t_eq_int(r, APP_OK, "空密码放行（开放网络）");

    /* 畸形 %XX：不猜、不截断，报 PARSE */
    r = prov_parse("ssid=Home%2&psk=12345678", 24, &c);
    t_eq_int(r, APP_ERR_PARSE, "末尾半截 %2 拒绝");
    r = prov_parse("ssid=Home%ZZ&psk=12345678", 25, &c);
    t_eq_int(r, APP_ERR_PARSE, "非十六进制 %ZZ 拒绝");

    /* 超长：SSID 33 字节、密码 64 字节 */
    {
        char body[128];
        snprintf(body, sizeof(body), "ssid=%033d&psk=12345678", 0);
        r = prov_parse(body, strlen(body), &c);
        t_eq_int(r, APP_ERR_INVALID_ARG, "SSID 33 字节拒绝");
        snprintf(body, sizeof(body), "ssid=Home&psk=%064d", 0);
        r = prov_parse(body, strlen(body), &c);
        t_eq_int(r, APP_ERR_INVALID_ARG, "密码 64 字节拒绝");
        /* 边界内：32 / 63 都要过 */
        snprintf(body, sizeof(body), "ssid=%032d&psk=12345678", 0);
        t_eq_int(prov_parse(body, strlen(body), &c), APP_OK, "SSID 32 字节接受");
        snprintf(body, sizeof(body), "ssid=Home&psk=%063d", 0);
        t_eq_int(prov_parse(body, strlen(body), &c), APP_OK, "密码 63 字节接受");
        /* 8 位密码下边界 */
        t_eq_int(prov_parse("ssid=Home&psk=12345678", 22, &c), APP_OK, "密码 8 位接受");
    }

    /* 内嵌 NUL：按 len 走，不越界、不当成字符串尾 */
    {
        const char body[] = { 's','s','i','d','=','H','o','\0','m','e','&','p','s','k','=','1','2','3','4','5','6','7','8' };
        r = prov_parse(body, sizeof(body), &c);
        t_eq_int(r, APP_OK, "内嵌 NUL 不截断后续解析");
        t_true(strlen(c.ssid) == 2, "SSID 在 NUL 处止（H o）");
        t_eq_str(c.psk, "12345678", "NUL 后的 psk 仍被解析");
    }

    /* NULL 参数 */
    t_eq_int(prov_parse(NULL, 0, &c), APP_ERR_INVALID_ARG, "NULL body 拒绝");
    t_eq_int(prov_parse("ssid=Home", 9, NULL), APP_ERR_INVALID_ARG, "NULL out 拒绝");

    /* parse() 仅用于确保畸形输入在 sanitizer 下不越界 */
    parse("ssid=%&psk=12345678");
    parse("ssid=Home&psk=%");
    parse("&&&");
    parse("");

    /* --- 热点名派生 --- */
    {
        char ap[32];
        prov_ap_ssid("AABBCCDDEEFF00112233445566778899", ap, sizeof(ap));
        t_eq_str(ap, "8899", "SN 末 4 位派生热点名");
        prov_ap_ssid("ABC", ap, sizeof(ap));
        t_eq_str(ap, "ABC", "短 SN 整体使用");
        prov_ap_ssid(NULL, ap, sizeof(ap));
        t_eq_str(ap, "", "NULL SN 空热点名");
        prov_ap_ssid("AABBCCDD", ap, 3);
        t_eq_str(ap, "CC", "极小缓冲区不越界、留 NUL（末4位CCDD取前2）");
    }

    return t_summary();
}
