/**
 * t_net_retry.c — 重试判定与退避曲线测试
 *
 * 「该不该重试」比「多久重试」更容易出事：401 无脑退避会持续把过期令牌往服务端打，
 * 404 无脑重试会让已解绑的设备永远停不下来。
 */
#include "t.h"

#include "net_retry.h"

static void test_classify(void)
{
    t_eq_int(net_classify_status(200), NET_ACT_OK, "1.1 200 OK");
    t_eq_int(net_classify_status(201), NET_ACT_OK, "1.2 201 OK");
    t_eq_int(net_classify_status(202), NET_ACT_OK, "1.3 202 OK（display 受理）");
    t_eq_int(net_classify_status(204), NET_ACT_OK, "1.4 204 OK");

    t_eq_int(net_classify_status(401), NET_ACT_AUTH, "1.5 401 换令牌");
    t_eq_int(net_classify_status(403), NET_ACT_AUTH, "1.6 403 换令牌（预签名签名不符也走这条）");

    t_eq_int(net_classify_status(404), NET_ACT_FAIL, "1.7 404 放弃（设备已解绑/资产已删）");

    t_eq_int(net_classify_status(408), NET_ACT_RETRY, "1.8 408 重试");
    t_eq_int(net_classify_status(425), NET_ACT_RETRY, "1.9 425 重试");
    t_eq_int(net_classify_status(429), NET_ACT_RETRY, "1.10 429 限流后重试");
    t_eq_int(net_classify_status(500), NET_ACT_RETRY, "1.11 500 重试");
    t_eq_int(net_classify_status(503), NET_ACT_RETRY, "1.12 503 重试");

    t_eq_int(net_classify_status(400), NET_ACT_FAIL, "1.13 400 放弃（客户端错误重试不改结果）");
    t_eq_int(net_classify_status(409), NET_ACT_FAIL, "1.14 409 放弃");
    t_eq_int(net_classify_status(422), NET_ACT_FAIL, "1.15 422 放弃");

    t_eq_int(net_classify_status(0), NET_ACT_RETRY, "1.16 未拿到响应 → 重试");
    t_eq_int(net_classify_status(-1), NET_ACT_RETRY, "1.17 连接失败 → 重试");
}

static void test_backoff_curve(void)
{
    net_backoff_t b;
    net_backoff_init(&b, 500, 30000, 12345);

    t_eq_int(net_backoff_nominal_ms(&b), 500, "2.1 首次 500ms");
    t_eq_int(net_backoff_attempts(&b), 0, "2.2 初始尝试次数 0");

    const uint32_t d1 = net_backoff_next_ms(&b);
    t_ok(d1 >= 400 && d1 <= 600, "2.3 首次退避在 ±20% 抖动区间内", NULL);
    t_eq_int(net_backoff_attempts(&b), 1, "2.4 取用后计数 +1");
    t_eq_int(net_backoff_nominal_ms(&b), 1000, "2.5 名义间隔翻倍");

    (void)net_backoff_next_ms(&b);
    t_eq_int(net_backoff_nominal_ms(&b), 2000, "2.6 再翻倍");
    (void)net_backoff_next_ms(&b);
    t_eq_int(net_backoff_nominal_ms(&b), 4000, "2.7 再翻倍");
}

static void test_backoff_cap(void)
{
    net_backoff_t b;
    net_backoff_init(&b, 500, 30000, 7);

    for (int i = 0; i < 20; i++) {
        const uint32_t d = net_backoff_next_ms(&b);
        if (d > 30000) {
            t_ok(0, "3.1 退避不得超过上限", NULL);
            return;
        }
    }
    t_ok(1, "3.1 退避不得超过上限", NULL);
    t_eq_int(net_backoff_nominal_ms(&b), 30000, "3.2 名义间隔收敛到上限");

    /* 长时间失败后仍不得因移位溢出给出乱数 */
    net_backoff_t b2;
    net_backoff_init(&b2, 500, 30000, 1);
    for (int i = 0; i < 300; i++) {
        (void)net_backoff_next_ms(&b2);
    }
    t_ok(net_backoff_next_ms(&b2) <= 30000, "3.3 255 次失败后仍不溢出", NULL);
    t_eq_int(net_backoff_attempts(&b2), 255, "3.4 尝试次数饱和在 255（不回到 0）");
}

static void test_backoff_reset(void)
{
    net_backoff_t b;
    net_backoff_init(&b, 500, 30000, 99);
    for (int i = 0; i < 6; i++) {
        (void)net_backoff_next_ms(&b);
    }
    t_ok(net_backoff_nominal_ms(&b) > 500, "4.1 多次失败后间隔已增大", NULL);

    net_backoff_on_success(&b);
    t_eq_int(net_backoff_attempts(&b), 0, "4.2 成功即清零");
    t_eq_int(net_backoff_nominal_ms(&b), 500, "4.3 间隔回到初始值（网络恢复不该还带着长退避）");
}

static void test_backoff_determinism(void)
{
    net_backoff_t a;
    net_backoff_t b;
    net_backoff_init(&a, 500, 30000, 42);
    net_backoff_init(&b, 500, 30000, 42);

    int same = 1;
    for (int i = 0; i < 8; i++) {
        if (net_backoff_next_ms(&a) != net_backoff_next_ms(&b)) {
            same = 0;
        }
    }
    t_ok(same, "5.1 同种子序列可复现（测试与日志对账需要）", NULL);

    net_backoff_t c;
    net_backoff_init(&c, 500, 30000, 43);
    int differs = 0;
    net_backoff_init(&a, 500, 30000, 42);
    for (int i = 0; i < 4; i++) {
        if (net_backoff_next_ms(&a) != net_backoff_next_ms(&c)) {
            differs = 1;
        }
    }
    t_ok(differs, "5.2 不同设备（不同种子）退避相位不同", NULL);

    /* 零种子不能退化成固定值 */
    net_backoff_t z;
    net_backoff_init(&z, 500, 30000, 0);
    t_ok(z.rnd != 0, "5.3 零种子被替换（否则抖动退化为常数）", NULL);
}

int main(void)
{
    t_begin("net_retry");
    test_classify();
    test_backoff_curve();
    test_backoff_cap();
    test_backoff_reset();
    test_backoff_determinism();
    return t_summary();
}
