/**
 * t_mqtt_url.c — mqtt_broker_url_from_base() 的 host 穷举
 *
 * broker 地址派生错了会怎样：设备一直连不上 broker，nudge 永远收不到，
 * 命令只能等 3s 轮询兜底 —— 功能不缺，但「加速器」名存实亡且日志里全是连接失败。
 * 这段是纯字符串逻辑（不碰 socket/esp-mqtt），所以在 host 上把派生表穷举完，
 * 好过上板拿真实 base_url 一次次试。
 *
 * 注意：app_mqtt.c 的固件半部在 #ifndef APP_MQTT_HOST_ONLY 内，
 * run.sh 用 -DAPP_MQTT_HOST_ONLY 只编纯函数半部，不会拉进 ESP-IDF 头文件。
 */
#include "t.h"

#include "app_mqtt.h"

static void test_derive(void)
{
    t_begin("mqtt_broker_url_from_base derive");

    char out[128];

    /* 派生表：取 scheme+host，端口固定 1883，丢弃原端口与 path */
    t_eq_int((long)mqtt_broker_url_from_base("http://192.168.1.10:8000", out, sizeof(out)),
             (long)APP_OK, "http with port -> ok");
    t_eq_str(out, "mqtt://192.168.1.10:1883", "http with port value");

    t_eq_int((long)mqtt_broker_url_from_base("https://api.example.com", out, sizeof(out)),
             (long)APP_OK, "https no port -> ok");
    t_eq_str(out, "mqtt://api.example.com:1883", "https no port value");

    /* path / query 一律丢弃 */
    t_eq_int((long)mqtt_broker_url_from_base("http://nas.local:8000/v1/devices?a=1", out, sizeof(out)),
             (long)APP_OK, "path/query ignored -> ok");
    t_eq_str(out, "mqtt://nas.local:1883", "path/query dropped");

    /* scheme 大小写不敏感，host 原样保留（与 http_slot 的口径一致） */
    t_eq_int((long)mqtt_broker_url_from_base("HTTPS://API.EXAMPLE.COM/v1", out, sizeof(out)),
             (long)APP_OK, "upper scheme -> ok");
    t_eq_str(out, "mqtt://API.EXAMPLE.COM:1883", "host preserved verbatim");

    /* 编译期缺省基址 */
    t_eq_int((long)mqtt_broker_url_from_base("http://127.0.0.1:8000", out, sizeof(out)),
             (long)APP_OK, "default base -> ok");
    t_eq_str(out, "mqtt://127.0.0.1:1883", "default base value");
}

static void test_reject(void)
{
    t_begin("mqtt_broker_url_from_base reject");

    char out[128];

    /* 无 scheme / 空串 / 非 http(s)：绝不臆造地址，失败时把 out 清成空串 */
    out[0] = 'X';
    t_true(mqtt_broker_url_from_base("192.168.1.10:8000", out, sizeof(out)) != APP_OK,
           "no scheme rejected");
    t_eq_str(out, "", "reject clears out");

    t_true(mqtt_broker_url_from_base("", out, sizeof(out)) != APP_OK, "empty base rejected");
    t_true(mqtt_broker_url_from_base("mqtt://host:1883", out, sizeof(out)) != APP_OK,
           "mqtt scheme rejected");
    t_true(mqtt_broker_url_from_base("ftp://host", out, sizeof(out)) != APP_OK,
           "non-http scheme rejected");
    t_true(mqtt_broker_url_from_base("http:///v1", out, sizeof(out)) != APP_OK,
           "empty host rejected");
    t_true(mqtt_broker_url_from_base("http://[::1]:8000", out, sizeof(out)) != APP_OK,
           "ipv6 literal rejected");
    t_true(mqtt_broker_url_from_base("http://u:p@host:8000", out, sizeof(out)) != APP_OK,
           "userinfo rejected");

    /* 超长 host + 小缓冲：返回 NO_MEM 而不是截断出一个错地址 */
    char longbase[256];
    longbase[0] = '\0';
    strcat(longbase, "http://");
    for (size_t i = strlen(longbase); i + 1U < sizeof(longbase); i++) {
        longbase[i] = 'a';
    }
    longbase[sizeof(longbase) - 1U] = '\0';
    char tiny[32];
    t_eq_int((long)mqtt_broker_url_from_base(longbase, tiny, sizeof(tiny)),
             (long)APP_ERR_NO_MEM, "overlong host -> NO_MEM");

    /* 恰好够 / 差一个字节 */
    char fit[22]; /* "mqtt://h:1883" = 13 字符 + NUL */
    t_eq_int((long)mqtt_broker_url_from_base("http://h", fit, sizeof(fit)),
             (long)APP_OK, "exact-fit buffer -> ok");
    t_eq_str(fit, "mqtt://h:1883", "exact-fit value");
    t_eq_int((long)mqtt_broker_url_from_base("http://h", fit, 13U),
             (long)APP_ERR_NO_MEM, "one byte short -> NO_MEM");

    /* 空参数 */
    t_true(mqtt_broker_url_from_base(NULL, out, sizeof(out)) != APP_OK, "null base rejected");
    t_true(mqtt_broker_url_from_base("http://h", NULL, sizeof(out)) != APP_OK, "null out rejected");
    t_true(mqtt_broker_url_from_base("http://h", out, 0U) != APP_OK, "zero cap rejected");
}

int main(void)
{
    test_derive();
    test_reject();
    return t_summary();
}
