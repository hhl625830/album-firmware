/**
 * t_display_config.c — display_config 纯解析 host 断言
 *
 * 关键不变量：任何非法字段都让**整份**配置作废，并保留上一次有效快照。
 * 这些判据吃的是不可信网络字节，只能靠穷举在 host 上钉死。
 */
#include "t.h"

#include "display_config.h"

static const char *const IDS[9] = {
    "11111111-1111-4111-8111-111111111111",
    "22222222-2222-4222-8222-222222222222",
    "33333333-3333-4333-8333-333333333333",
    "44444444-4444-4444-8444-444444444444",
    "55555555-5555-4555-8555-555555555555",
    "66666666-6666-4666-8666-666666666666",
    "77777777-7777-4777-8777-777777777777",
    "88888888-8888-4888-8888-888888888888",
    "99999999-9999-4999-8999-999999999999",
};

/** 拼一份完整合法配置；playlist 取前 n 个，interval 可覆盖。 */
static void good(char *out, size_t cap, unsigned n, unsigned interval)
{
    size_t w = 0;
    w += (size_t)snprintf(out + w, cap - w,
        "{\"commands\":[],\"display_config\":{"
        "\"quiet_hours\":{\"start\":\"22:00\",\"end\":\"07:00\"},"
        "\"slideshow\":{\"interval_ms\":%u},"
        "\"album\":{\"template_id\":\"recent_upload\",\"playlist\":[", interval);
    for (unsigned i = 0; i < n; i++) {
        w += (size_t)snprintf(out + w, cap - w, "%s\"%s\"", (i == 0U) ? "" : ",", IDS[i]);
    }
    (void)snprintf(out + w, cap - w,
        "]},\"portrait_pairs\":[[\"%s\",\"%s\"]]}}", IDS[0], IDS[1]);
}

int main(void)
{
    char body[2048];
    display_config_t t;
    app_err_t r;

    t_begin("display_config 解析");

    display_config_reset_for_test();
    {
        const display_config_t *d = display_config_snapshot();
        t_eq_int(d->quiet.start_hour, 22, "缺省免打扰起 22");
        t_eq_int(d->quiet.end_hour, 7, "缺省免打扰止 07");
        t_eq_int((int)d->slideshow.interval_ms, 0, "缺省 interval=0（用骨架常量）");
        t_eq_int((int)d->pairs.count, 0, "缺省无竖屏配对");
        t_true(display_config_in_quiet(d, 23, 30), "缺省 23:30 在免打扰");
        t_true(display_config_in_quiet(d, 6, 59), "缺省 06:59 在免打扰");
        t_true(!display_config_in_quiet(d, 12, 0), "缺省 12:00 不在免打扰");
    }

    good(body, sizeof(body), 9, 60000U);
    r = display_config_parse(body, strlen(body), &t);
    t_eq_int(r, APP_OK, "合法整份解析 OK");
    t_eq_int(t.album.count, 9, "playlist 9 条接受");
    t_eq_str(t.album.template_id, "recent_upload", "模板 ID");
    t_eq_str(t.album.playlist[8], IDS[8], "列表末条保序");
    t_eq_int((int)t.slideshow.interval_ms, 60000, "interval 原样透传");
    t_eq_int(t.pairs.count, 1, "竖屏配对 1 对");
    t_eq_str(t.pairs.pairs[0][0], IDS[0], "配对第一张");

    /* 发布到快照后，再喂非法报文必须整份作废、快照字节不变 */
    (void)display_config_parse(body, strlen(body), NULL);
    const display_config_t *kept = display_config_snapshot();
    char before[sizeof(display_config_t)];
    memcpy(before, kept, sizeof(before));

    /* --- 非法整份作废 --- */
    {
        const char *bad_hour =
            "{\"display_config\":{\"quiet_hours\":{\"start\":\"25:00\",\"end\":\"07:00\"},"
            "\"slideshow\":{\"interval_ms\":1000},\"album\":{\"template_id\":\"favorite\","
            "\"playlist\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]}}}";
        t_eq_int(display_config_parse(bad_hour, strlen(bad_hour), NULL), APP_ERR_PARSE,
                 "25:00 整份作废");
        t_true(memcmp(before, display_config_snapshot(), sizeof(before)) == 0, "非法后快照字节不变");
    }
    {
        const char *bad_time =
            "{\"display_config\":{\"quiet_hours\":{\"start\":\"22:00\",\"end\":\"07:6\"},"
            "\"slideshow\":{\"interval_ms\":1000},\"album\":{\"template_id\":\"favorite\","
            "\"playlist\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]}}}";
        t_eq_int(display_config_parse(bad_time, strlen(bad_time), NULL), APP_ERR_PARSE,
                 "非法 HH:MM 整份作废");
        t_true(memcmp(before, display_config_snapshot(), sizeof(before)) == 0, "非法 HH:MM 后快照不变");
    }
    {
        const char *bad_tpl =
            "{\"display_config\":{\"quiet_hours\":{\"start\":\"22:00\",\"end\":\"07:00\"},"
            "\"slideshow\":{\"interval_ms\":1000},\"album\":{\"template_id\":\"no_such_album\","
            "\"playlist\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]}}}";
        t_eq_int(display_config_parse(bad_tpl, strlen(bad_tpl), NULL), APP_ERR_PARSE,
                 "未知 template_id 整份作废");
        t_true(memcmp(before, display_config_snapshot(), sizeof(before)) == 0, "未知模板后快照不变");
    }

    good(body, sizeof(body), 9, 60000U);
    {
        char *p = strstr(body, IDS[3]);
        p[0] = 'X'; /* 破坏 uuid 形状 */
    }
    t_eq_int(display_config_parse(body, strlen(body), NULL), APP_ERR_PARSE, "非法 asset_id 整份作废");
    t_true(memcmp(before, display_config_snapshot(), sizeof(before)) == 0, "非法 id 后快照不变");

    /* 10 条 playlist：超长直接作废，不截断 */
    {
        char over[2048];
        size_t w = 0;
        w += (size_t)snprintf(over + w, sizeof(over) - w,
            "{\"display_config\":{\"quiet_hours\":{\"start\":\"22:00\",\"end\":\"07:00\"},"
            "\"slideshow\":{\"interval_ms\":1000},\"album\":{\"template_id\":\"favorite\",\"playlist\":[");
        for (unsigned i = 0; i < 10U; i++) {
            w += (size_t)snprintf(over + w, sizeof(over) - w, "%s\"%s\"", (i == 0U) ? "" : ",", IDS[i % 9]);
        }
        (void)snprintf(over + w, sizeof(over) - w, "]}}}");
        t_eq_int(display_config_parse(over, strlen(over), NULL), APP_ERR_PARSE, "playlist 10 条整份作废");
    }

    /* 竖屏对必须恰好两个 id：只有一张要在解析期整份拒绝（渲染期另有单张回退） */
    {
        char one[1024];
        (void)snprintf(one, sizeof(one),
            "{\"display_config\":{\"quiet_hours\":{\"start\":\"22:00\",\"end\":\"07:00\"},"
            "\"slideshow\":{\"interval_ms\":1000},"
            "\"album\":{\"template_id\":\"favorite\",\"playlist\":[\"%s\"]},"
            "\"portrait_pairs\":[[\"%s\"]]}}", IDS[0], IDS[0]);
        t_eq_int(display_config_parse(one, strlen(one), NULL), APP_ERR_PARSE,
                 "竖屏对只有一张 → 整份作废");
    }

    /* --- 字段夹紧 --- */
    good(body, sizeof(body), 2, 1U);
    t_eq_int(display_config_parse(body, strlen(body), &t), APP_OK, "interval=1 解析 OK");
    t_eq_int((int)t.slideshow.interval_ms, DISPLAY_INTERVAL_MIN_MS, "interval 夹紧到下限");
    good(body, sizeof(body), 2, 999999999U);
    t_eq_int(display_config_parse(body, strlen(body), &t), APP_OK, "超长 interval 解析 OK");
    t_eq_int((int)t.slideshow.interval_ms, DISPLAY_INTERVAL_MAX_MS, "interval 夹紧到上限");
    good(body, sizeof(body), 2, 0U);
    t_eq_int(display_config_parse(body, strlen(body), &t), APP_OK, "interval=0 合法");
    t_eq_int((int)t.slideshow.interval_ms, 0, "0 保留为「用设备骨架常量」");

    /* --- 可选字段缺省 --- */
    {
        const char *mini =
            "{\"display_config\":{\"quiet_hours\":{\"start\":\"08:00\",\"end\":\"20:00\"},"
            "\"slideshow\":{\"interval_ms\":5000},"
            "\"album\":{\"template_id\":\"today_memory\",\"playlist\":[\""
            "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]}}}";
        t_eq_int(display_config_parse(mini, strlen(mini), &t), APP_OK, "无 portrait_pairs 合法");
        t_eq_int((int)t.pairs.count, 0, "缺省 0 对");
        t_true(!display_config_in_quiet(&t, 23, 0), "08:00-20:00 时段 23:00 非免打扰");
        t_true(display_config_in_quiet(&t, 12, 0), "08:00-20:00 时段 12:00 免打扰");
    }

    /* pair_for：命中给搭档；未命中 false；只有一张回退 */
    good(body, sizeof(body), 2, 1000U);
    (void)display_config_parse(body, strlen(body), &t);
    {
        char peer[40];
        t_true(display_config_pair_for(&t, IDS[0], peer, sizeof(peer)), "第一张命中配对");
        t_eq_str(peer, IDS[1], "搭档是第二张");
        t_true(display_config_pair_for(&t, IDS[1], peer, sizeof(peer)), "第二张也能反查");
        t_eq_str(peer, IDS[0], "搭档是第一张");
        t_true(!display_config_pair_for(&t, IDS[5], peer, sizeof(peer)), "非配对张未命中");
    }

    /* 缺字段 / 空输入 */
    t_eq_int(display_config_parse("{\"commands\":[]}", 15, &t), APP_ERR_NOT_FOUND, "缺 display_config");
    t_eq_int(display_config_parse(NULL, 0, &t), APP_ERR_INVALID_ARG, "NULL 输入拒绝");

    /* display_config_changed：pending 每 3s 重发同一份配置，必须判「没变」，
     * 否则消费方每次重init，轮播节拍永远攒不够（真机 0 次自动换图的根因之一）。 */
    t_begin("display_config_changed 只认真变化");
    {
        display_config_t a;
        display_config_t b;
        good(body, sizeof(body), 3, 30000U);
        (void)display_config_parse(body, strlen(body), &a);
        (void)display_config_parse(body, strlen(body), &b);
        t_true(!display_config_changed(&a, &b), "同一份报文重复解析 = 没变");

        good(body, sizeof(body), 3, 60000U);
        (void)display_config_parse(body, strlen(body), &b);
        t_true(display_config_changed(&a, &b), "interval 变了要通知");

        good(body, sizeof(body), 2, 30000U);
        (void)display_config_parse(body, strlen(body), &b);
        t_true(display_config_changed(&a, &b), "playlist 变短要通知");

        good(body, sizeof(body), 3, 30000U);
        (void)display_config_parse(body, strlen(body), &b);
        {
            /* 顺序变了但内容相同：模板顺序即云端排序语义，必须算变化 */
            char swapped[DISPLAY_ASSET_ID_MAX];
            memcpy(swapped, b.album.playlist[0], sizeof(swapped));
            memcpy(b.album.playlist[0], b.album.playlist[1], DISPLAY_ASSET_ID_MAX);
            memcpy(b.album.playlist[1], swapped, DISPLAY_ASSET_ID_MAX);
        }
        t_true(display_config_changed(&a, &b), "playlist 顺序变了要通知");

        good(body, sizeof(body), 3, 30000U);
        (void)display_config_parse(body, strlen(body), &b);
        b.quiet.end_hour = 8U;
        t_true(display_config_changed(&a, &b), "免打扰时段变了要通知");

        {
            display_config_t d;
            display_config_default(&d);
            t_true(display_config_changed(&d, &a), "缺省 → 首次成功解析要通知");
            t_true(!display_config_changed(&d, &d), "两份都未解析过 = 不通知");
            t_true(display_config_changed(NULL, &a), "NULL 与有效快照 = 变化");
            t_true(!display_config_changed(NULL, NULL), "同指针 NULL = 没变");
        }
    }

    return t_summary();
}
