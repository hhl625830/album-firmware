/**
 * t_voice_query.c — 上行响应解析与状态码分类（设计 §2.10b 的 12 行映射表）
 *
 * 为什么这张表必须在 host 上穷举：它决定**用户看到哪句话**。
 *   - 把 `asr.status=empty` 当成 not_found → 用户明明说了话，屏上说"没有找到"，他会去换说法；
 *   - 把 400/413 当成"网络不好" → 我方 bug（WAV 头错、上限算错）永远伪装成用户的网差；
 *   - 把 502/504 当成"网络不好" → 后端故障被算成家庭 Wi-Fi 问题。
 * 这些错**都不会**在真机上抛异常，只会让对客指标悄悄变差。
 *
 * 字面量是照着后端 `voice.service.ts` 的真实返回形状手写的（字段名逐字对齐）。
 * 真实字节样本另有用途（见 fixtures 的契约测试），这里要的是**穷举**，不是真实。
 */
#include "voice_query.h"

#include <stdio.h>
#include <string.h>

#include "t.h"

/* 真实后端响应样本（fetch_fixtures.mjs 生成）。体积上限与 t_fixture 一致 */
#define FIX_BUF_MAX (64 * 1024)
static char s_dir[512];
static char g_fx_matched[FIX_BUF_MAX];
static char g_fx_empty[FIX_BUF_MAX];
static char g_fx_nf[FIX_BUF_MAX];
static char g_fx_413[FIX_BUF_MAX];

static size_t load_fixture(const char *name, char *out, size_t cap)
{
    if (s_dir[0] == '\0') {
        return 0;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", s_dir, name);
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        printf("  缺少 fixture：%s\n", path);
        return 0;
    }
    const size_t n = fread(out, 1, cap - 1, fp);
    fclose(fp);
    out[n] = '\0';
    return n;
}

/* 一个合法 uuid（36 位，含 '-'，不全为 '0'） */
#define U1 "6c1e4f2a-1b3c-4d5e-8f90-a1b2c3d4e5f6"
#define U2 "11111111-2222-4333-8444-555555555555"

/** matched，两张候选，带全部遥测字段 */
static const char *J_MATCHED =
    "{\"turn_id\":\"t1\",\"transcript\":\"找一下去年在海边拍的照片\","
    "\"asr\":{\"status\":\"ok\",\"ms\":620,\"provider\":\"openai-compat\"},"
    "\"result\":{\"status\":\"matched\",\"engine\":\"stub-recent\",\"items\":["
    "{\"asset_id\":\"" U1 "\",\"score\":0.82,\"low_confidence\":false},"
    "{\"asset_id\":\"" U2 "\",\"score\":0.41,\"low_confidence\":false}]},"
    "\"latency_ms\":{\"asr\":620,\"search\":12,\"total\":645}}";

/** degraded：引擎降级但仍有候选（PRD §5 L4：出图 + 角标） */
static const char *J_DEGRADED =
    "{\"transcript\":\"海边\",\"asr\":{\"status\":\"ok\",\"ms\":300},"
    "\"result\":{\"status\":\"degraded\",\"engine\":\"stub-local\",\"items\":["
    "{\"asset_id\":\"" U1 "\",\"score\":0.5,\"low_confidence\":true}]},"
    "\"latency_ms\":{\"asr\":300,\"search\":4,\"total\":310}}";

/** not_found：一个候选都没有 */
static const char *J_NOT_FOUND =
    "{\"transcript\":\"不存在的词\",\"asr\":{\"status\":\"ok\",\"ms\":210},"
    "\"result\":{\"status\":\"not_found\",\"engine\":\"stub-recent\",\"items\":[]},"
    "\"latency_ms\":{\"asr\":210,\"search\":3,\"total\":215}}";

/** asr_empty：HTTP **200**，后端给的是 not_found + 空 items */
static const char *J_ASR_EMPTY =
    "{\"transcript\":\"\",\"asr\":{\"status\":\"empty\",\"ms\":180,\"provider\":\"mock\"},"
    "\"result\":{\"status\":\"not_found\",\"engine\":\"stub-recent\",\"items\":[]},"
    "\"latency_ms\":{\"asr\":180,\"search\":0,\"total\":180}}";

/** low_confidence：有文本就继续查结果 */
static const char *J_LOW_MATCHED =
    "{\"transcript\":\"海\",\"asr\":{\"status\":\"low_confidence\",\"ms\":400},"
    "\"result\":{\"status\":\"matched\",\"items\":[{\"asset_id\":\"" U1 "\"}]}}";

static const char *J_LOW_NOT_FOUND =
    "{\"transcript\":\"海\",\"asr\":{\"status\":\"low_confidence\",\"ms\":400},"
    "\"result\":{\"status\":\"not_found\",\"items\":[]}}";

/** 缺 asr.status */
static const char *J_NO_ASR_STATUS =
    "{\"asr\":{\"ms\":100},\"result\":{\"status\":\"matched\",\"items\":[{\"asset_id\":\"" U1 "\"}]}}";

/** asr.status 拼错 */
static const char *J_BAD_ASR_STATUS =
    "{\"asr\":{\"status\":\"done\"},\"result\":{\"status\":\"matched\",\"items\":[]}}";

/** 缺 result.status */
static const char *J_NO_RESULT_STATUS =
    "{\"asr\":{\"status\":\"ok\",\"ms\":100},\"result\":{\"items\":[]}}";

/** result.status 是未知值 */
static const char *J_BAD_RESULT_STATUS =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"partial\",\"items\":[]}}";

/** matched 但 items 缺失 */
static const char *J_NO_ITEMS =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"matched\"}}";

/** degraded 但零候选 */
static const char *J_DEGRADED_EMPTY =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"degraded\",\"items\":[]}}";

/** 11 张：超出产品上限 9，应被截断而不是报错 */
static const char *J_ELEVEN =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"matched\",\"items\":["
    "{\"asset_id\":\"00000001-0000-4000-8000-000000000001\"},"
    "{\"asset_id\":\"00000002-0000-4000-8000-000000000002\"},"
    "{\"asset_id\":\"00000003-0000-4000-8000-000000000003\"},"
    "{\"asset_id\":\"00000004-0000-4000-8000-000000000004\"},"
    "{\"asset_id\":\"00000005-0000-4000-8000-000000000005\"},"
    "{\"asset_id\":\"00000006-0000-4000-8000-000000000006\"},"
    "{\"asset_id\":\"00000007-0000-4000-8000-000000000007\"},"
    "{\"asset_id\":\"00000008-0000-4000-8000-000000000008\"},"
    "{\"asset_id\":\"00000009-0000-4000-8000-000000000009\"},"
    "{\"asset_id\":\"0000000a-0000-4000-8000-00000000000a\"},"
    "{\"asset_id\":\"0000000b-0000-4000-8000-00000000000b\"}]}}";

/** 非法字符（'z' 不是 hex） */
static const char *J_BAD_ID_CHAR =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"matched\",\"items\":["
    "{\"asset_id\":\"zzzzzzzz-0000-4000-8000-000000000001\"}]}}";

/** 全 0 的 uuid：占位值，不能当成资产 */
static const char *J_ZERO_ID =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"matched\",\"items\":["
    "{\"asset_id\":\"00000000-0000-0000-0000-000000000000\"}]}}";

/** 重复 id：列表错位比空列表更糟 */
static const char *J_DUP_ID =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"matched\",\"items\":["
    "{\"asset_id\":\"" U1 "\"},{\"asset_id\":\"" U1 "\"}]}}";

/** 长度不对（35 位） */
static const char *J_SHORT_ID =
    "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"matched\",\"items\":["
    "{\"asset_id\":\"6c1e4f2a-1b3c-4d5e-8f90-a1b2c3d4e5f\"}]}}";

/** 超长 transcript：应被截断到 APP_VOICE_TRANSCRIPT_MAX-1，不是错误 */
static char J_LONG_TEXT[512];

static void build_long_text(void)
{
    /* 200 个 'a'：远超声明的 96 字节 */
    const char *pre = "{\"transcript\":\"";
    const char *post = "\",\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"not_found\",\"items\":[]}}";
    size_t o = 0;
    o += (size_t)snprintf(J_LONG_TEXT + o, sizeof(J_LONG_TEXT) - o, "%s", pre);
    for (int i = 0; i < 200; i++) {
        J_LONG_TEXT[o++] = 'a';
    }
    (void)snprintf(J_LONG_TEXT + o, sizeof(J_LONG_TEXT) - o, "%s", post);
}

/** 解析成功并断言 kind */
static void expect_kind(const char *json, voice_qr_kind_t want, const char *name)
{
    voice_query_result_t r;
    const app_err_t err = voice_query_parse(json, strlen(json), &r);
    if (err != APP_OK) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s parse err=%d", name, (int)err);
        t_true(false, buf);
        return;
    }
    t_eq_int((long)r.kind, (long)want, name);
}

/** 解析失败必须是 APP_ERR_PARSE */
static void expect_parse_fail(const char *json, const char *name)
{
    voice_query_result_t r;
    const app_err_t err = voice_query_parse(json, strlen(json), &r);
    t_eq_int((long)err, (long)APP_ERR_PARSE, name);
}

int main(int argc, char **argv)
{
    t_begin("voice_query");

    build_long_text();

    if (argc >= 2) {
        snprintf(s_dir, sizeof(s_dir), "%s", argv[1]);
    }

    /* ================= 1. 200 的三条正常路径 ================= */
    {
        voice_query_result_t r;
        t_eq_int((long)voice_query_parse(J_MATCHED, strlen(J_MATCHED), &r), (long)APP_OK,
                 "matched 解析成功");
        t_eq_int((long)r.kind, (long)VQR_MATCHED, "matched → VQR_MATCHED");
        t_eq_int(r.items.count, 2, "matched 两张候选");
        t_eq_str(r.items.asset_id[0], U1, "第 1 张 id 正确");
        t_eq_str(r.items.asset_id[1], U2, "第 2 张 id 正确");
        t_eq_int(r.items.flags & APP_SEARCH_FLAG_DEGRADED, 0, "matched 不带降级位");
        t_eq_int(r.asr_ms, 620, "asr.ms 读到");
        t_eq_int(r.search_ms, 12, "latency_ms.search 读到");
        t_eq_int(r.total_ms, 645, "latency_ms.total 读到");
        t_eq_str(r.transcript, "找一下去年在海边拍的照片", "transcript 读到（只进日志）");

        t_eq_int((long)voice_query_parse(J_DEGRADED, strlen(J_DEGRADED), &r), (long)APP_OK,
                 "degraded 解析成功");
        t_eq_int((long)r.kind, (long)VQR_DEGRADED, "degraded → VQR_DEGRADED（出图 + 角标）");
        t_eq_int(r.items.count, 1, "degraded 仍带候选（不许丢）");
        t_true((r.items.flags & APP_SEARCH_FLAG_DEGRADED) != 0, "degraded 置 flags 位");
        /* flags 必须能被 app_search_is_degraded 从「载荷」独立读出来 ——
         * ui_model 走的就是那条路（只读 1 字节，不复制表） */
        {
            uint8_t payload[APP_SEARCH_FLAGS_OFF(APP_SEARCH_MAX) + 1U];
            memset(payload, 0, sizeof(payload));
            payload[0] = r.items.count;
            memcpy(payload + 1, r.items.asset_id[0], APP_SEARCH_ID_LEN);
            payload[APP_SEARCH_FLAGS_OFF(r.items.count)] = r.items.flags;
            t_true(app_search_is_degraded(payload, APP_SEARCH_FLAGS_OFF(r.items.count) + 1U),
                   "载荷尾部 flags 可被 app_search_is_degraded 读出");
        }

        t_eq_int((long)voice_query_parse(J_NOT_FOUND, strlen(J_NOT_FOUND), &r), (long)APP_OK,
                 "not_found 解析成功");
        t_eq_int((long)r.kind, (long)VQR_NOT_FOUND, "not_found → VQR_NOT_FOUND");
        t_eq_int(r.items.count, 0, "not_found 无候选");
        t_eq_int(r.asr_ms, 210, "not_found 仍带 asr_ms（遥测要分开计）");
    }

    /* ================= 2. asr.status 的三态（最容易错的一处） ================= */
    {
        voice_query_result_t r;
        t_eq_int((long)voice_query_parse(J_ASR_EMPTY, strlen(J_ASR_EMPTY), &r), (long)APP_OK,
                 "asr_empty 是 200，解析成功");
        t_eq_int((long)r.kind, (long)VQR_ASR_EMPTY, "asr.status=empty → VQR_ASR_EMPTY（没听清）");
        /* 关键断言：后端在 empty 时给的是 result.status=not_found，
         * 若实现去看 result 就会得到 NOT_FOUND —— 那是另一句话 */
        t_true(r.kind != VQR_NOT_FOUND, "asr_empty 不许退化成 not_found（文案不同）");
        t_eq_int(r.asr_ms, 180, "asr_empty 的 asr.ms 仍要记（遥测分开计）");

        expect_kind(J_LOW_MATCHED, VQR_MATCHED, "low_confidence + matched → MATCHED");
        expect_kind(J_LOW_NOT_FOUND, VQR_NOT_FOUND, "low_confidence + not_found → NOT_FOUND");
    }

    /* ================= 3. 报文非法（我方/后端契约漂移） ================= */
    {
        expect_parse_fail(J_NO_ASR_STATUS, "缺 asr.status → PARSE");
        expect_parse_fail(J_BAD_ASR_STATUS, "未知 asr.status → PARSE");
        expect_parse_fail(J_NO_RESULT_STATUS, "缺 result.status → PARSE");
        expect_parse_fail(J_BAD_RESULT_STATUS, "未知 result.status → PARSE");
        expect_parse_fail(J_NO_ITEMS, "matched 缺 items 数组 → PARSE");
        expect_parse_fail(J_BAD_ID_CHAR, "asset_id 含非 hex 字符 → PARSE");
        expect_parse_fail(J_ZERO_ID, "asset_id 全 0 → PARSE");
        expect_parse_fail(J_DUP_ID, "重复 asset_id → PARSE");
        expect_parse_fail(J_SHORT_ID, "asset_id 长度 35 → PARSE");
        expect_parse_fail("", "空正文 → PARSE");
        expect_parse_fail("null", "JSON null → PARSE");

        /* 失败时 out 必须被清零（调用方可能复用栈变量） */
        voice_query_result_t r;
        memset(&r, 0xFF, sizeof(r));
        (void)voice_query_parse(J_BAD_ASR_STATUS, strlen(J_BAD_ASR_STATUS), &r);
        t_eq_int(r.items.count, 0, "解析失败后 count 归零");
        t_eq_int(r.transcript[0], 0, "解析失败后 transcript 为空");

        t_eq_int((long)voice_query_parse(NULL, 0, &r), (long)APP_ERR_INVALID_ARG, "json NULL → INVALID_ARG");
        t_eq_int((long)voice_query_parse(J_MATCHED, strlen(J_MATCHED), NULL),
                 (long)APP_ERR_INVALID_ARG, "out NULL → INVALID_ARG");
    }

    /* ================= 4. 边界：上限截断 / 零候选 / 超长文本 ================= */
    {
        voice_query_result_t r;
        t_eq_int((long)voice_query_parse(J_ELEVEN, strlen(J_ELEVEN), &r), (long)APP_OK,
                 "11 张不报错");
        t_eq_int(r.items.count, 9, "11 张截断到产品上限 9");

        t_eq_int((long)voice_query_parse(J_DEGRADED_EMPTY, strlen(J_DEGRADED_EMPTY), &r),
                 (long)APP_OK, "degraded 零候选不报错");
        t_eq_int((long)r.kind, (long)VQR_NOT_FOUND, "degraded 零候选 → NOT_FOUND（无结果可标）");

        t_eq_int((long)voice_query_parse(J_LONG_TEXT, strlen(J_LONG_TEXT), &r), (long)APP_OK,
                 "超长 transcript 不影响结论");
        t_eq_int((long)r.kind, (long)VQR_NOT_FOUND, "超长 transcript + not_found");
        t_eq_int((long)strlen(r.transcript), (long)(APP_VOICE_TRANSCRIPT_MAX - 1),
                 "transcript 截断到上限 - 1");

        /* 遥测缺失不报错：老后端/降级实现可能不带 latency_ms */
        const char *minimal =
            "{\"asr\":{\"status\":\"ok\"},\"result\":{\"status\":\"not_found\"}}";
        t_eq_int((long)voice_query_parse(minimal, strlen(minimal), &r), (long)APP_OK,
                 "只有两个 status 也能解析");
        t_eq_int(r.asr_ms, 0, "缺 asr.ms → 0");
        t_eq_int(r.search_ms, 0, "缺 latency_ms.search → 0");
        t_eq_int(r.total_ms, 0, "缺 latency_ms.total → 0");
        t_eq_int(r.transcript[0], 0, "缺 transcript → 空串");
    }

    /* ================= 5. 状态码 → 结论（12 行映射表逐行） ================= */
    {
        /* 200 是"正文说了算"，本函数不许返回 MATCHED —— 那会让
         * 「忘了看 status 就调我」的调用方直接宣布出图成功 */
        t_eq_int((long)voice_query_classify_status(200), (long)VQR_NET_FAIL, "200 不返回 MATCHED");
        t_eq_int((long)voice_query_classify_status(201), (long)VQR_NET_FAIL, "201 同上");

        /* 我方 bug：必须 ERROR 日志，文案仍是"网络不太好" */
        t_eq_int((long)voice_query_classify_status(400), (long)VQR_BAD_RESP, "400 → BAD_RESP");
        t_eq_int((long)voice_query_classify_status(413), (long)VQR_BAD_RESP, "413 → BAD_RESP");

        /* 凭据 / 限流 */
        t_eq_int((long)voice_query_classify_status(401), (long)VQR_NET_FAIL, "401 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(403), (long)VQR_NET_FAIL, "403 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(409), (long)VQR_NET_FAIL, "409 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(429), (long)VQR_NET_FAIL, "429 → NET_FAIL");

        /* 后端故障：用户能做的事与"没听清"相同 */
        t_eq_int((long)voice_query_classify_status(502), (long)VQR_ASR_EMPTY, "502 → ASR_EMPTY");
        t_eq_int((long)voice_query_classify_status(504), (long)VQR_ASR_EMPTY, "504 → ASR_EMPTY");

        /* 其余一律按环境问题 */
        t_eq_int((long)voice_query_classify_status(404), (long)VQR_NET_FAIL, "404 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(418), (long)VQR_NET_FAIL, "418 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(500), (long)VQR_NET_FAIL, "500 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(503), (long)VQR_NET_FAIL, "503 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(0), (long)VQR_NET_FAIL, "status=0 → NET_FAIL");
        t_eq_int((long)voice_query_classify_status(-1), (long)VQR_NET_FAIL, "-1（没拿到响应）→ NET_FAIL");

        /* 只有 502/504 会变成"没听清"，其它失败都不许 —— 反过来会让
         * 「后端挂了」显示成「用户没说话」，把故障藏起来 */
        t_true(voice_query_classify_status(400) != VQR_ASR_EMPTY, "400 不许说成没听清");
        t_true(voice_query_classify_status(429) != VQR_ASR_EMPTY, "429 不许说成没听清");
    }

    /* ================= 6. 枚举名（日志/控制台拼串的唯一来源） ================= */
    {
        t_eq_str(voice_query_kind_name(VQR_MATCHED), "matched", "kind_name matched");
        t_eq_str(voice_query_kind_name(VQR_DEGRADED), "degraded", "kind_name degraded");
        t_eq_str(voice_query_kind_name(VQR_NOT_FOUND), "not_found", "kind_name not_found");
        t_eq_str(voice_query_kind_name(VQR_ASR_EMPTY), "asr_empty", "kind_name asr_empty");
        t_eq_str(voice_query_kind_name(VQR_BAD_RESP), "bad_resp", "kind_name bad_resp");
        t_eq_str(voice_query_kind_name(VQR_NET_FAIL), "net_fail", "kind_name net_fail");
        t_eq_str(voice_query_kind_name((voice_qr_kind_t)99), "unknown", "越界值 → unknown");
        /* 枚举值不许被改动：日志与遥测的历史数据按数字对齐 */
        t_eq_int((long)VQR_MATCHED, 0, "VQR_MATCHED == 0（与设计文档一致）");
        t_eq_int((long)VQR_DEGRADED, 1, "VQR_DEGRADED == 1");
        t_eq_int((long)VQR_NOT_FOUND, 2, "VQR_NOT_FOUND == 2");
        t_eq_int((long)VQR_ASR_EMPTY, 3, "VQR_ASR_EMPTY == 3");
        t_eq_int((long)VQR_BAD_RESP, 4, "VQR_BAD_RESP == 4");
        t_eq_int((long)VQR_NET_FAIL, 5, "VQR_NET_FAIL == 5（末尾追加，不改前五个）");
    }

    /* ================= 7. 真实后端样本（契约测试） =================
     *
     * 只有 run.sh 传了 fixtures 目录（存在 pending.json）才会走到这里。
     * 字面量穷举再全也抓不到"后端改了字段名" —— 只有真实字节能做到：
     * 后端哪天把 `asr.status` 改名、把 `latency_ms` 挪了位置，
     * 下面这四条会立刻红，而不是等真机联调才发现。
     */
    if (s_dir[0] != '\0') {
        const size_t nm = load_fixture("voice_query_matched.json", g_fx_matched, sizeof(g_fx_matched));
        const size_t ne = load_fixture("voice_query_asr_empty.json", g_fx_empty, sizeof(g_fx_empty));
        const size_t nn = load_fixture("voice_query_not_found.json", g_fx_nf, sizeof(g_fx_nf));
        const size_t n4 = load_fixture("voice_query_413.json", g_fx_413, sizeof(g_fx_413));

        t_true(nm > 0, "matched fixture 已落盘");
        t_true(ne > 0, "asr_empty fixture 已落盘");
        t_true(nn > 0, "not_found fixture 已落盘");
        t_true(n4 > 0, "413 fixture 已落盘");

        if (nm > 0) {
            voice_query_result_t r;
            t_eq_int((long)voice_query_parse(g_fx_matched, nm, &r), (long)APP_OK,
                     "真实 matched 能解析");
            t_eq_int((long)r.kind, (long)VQR_MATCHED, "真实 matched → VQR_MATCHED");
            t_true(r.items.count >= 1, "真实 matched 至少一张候选");
            t_eq_int(r.items.flags & APP_SEARCH_FLAG_DEGRADED, 0, "真实 matched 不带降级位");
            t_eq_str(r.transcript, "找一下去年在海边拍的照片", "真实 matched 的 transcript 是原句");
            /* mock ASR 的 ms 恒为 0（桩实现不耗时），所以这里只断言"字段存在且不脏"，
             * 不断言 >0 —— 那在真 ASR 之前会永远红 */
            t_eq_int(r.asr_ms, 0, "真实 matched 的 asr_ms 来自桩实现（=0）");
        }

        if (ne > 0) {
            voice_query_result_t r;
            t_eq_int((long)voice_query_parse(g_fx_empty, ne, &r), (long)APP_OK,
                     "真实 asr_empty 能解析");
            t_eq_int((long)r.kind, (long)VQR_ASR_EMPTY, "真实 asr_empty → VQR_ASR_EMPTY（200 不是错误）");
            t_eq_int(r.items.count, 0, "真实 asr_empty 不触发检索（items 空）");
            t_eq_int(r.transcript[0], 0, "真实 asr_empty 无文本");
        }

        if (nn > 0) {
            voice_query_result_t r;
            t_eq_int((long)voice_query_parse(g_fx_nf, nn, &r), (long)APP_OK,
                     "真实 not_found 能解析");
            t_eq_int((long)r.kind, (long)VQR_NOT_FOUND, "真实 not_found → VQR_NOT_FOUND");
            t_eq_int(r.items.count, 0, "真实 not_found 无候选");
        }

        if (n4 > 0) {
            /* 413 的**正文不走 parse**（那是 4xx，字段名是 code/message，不是 asr/result）。
             * 固件侧对它只做一件事：按状态码分类。这里既断言分类，也断言
             * "若有人误把 4xx 正文丢进 parse"会得到 PARSE 而不是 VQR_MATCHED ——
             * 防的是把错误体当成成功结果。 */
            t_eq_int((long)voice_query_classify_status(413), (long)VQR_BAD_RESP,
                     "真实 413 → 状态码分类 BAD_RESP");
            voice_query_result_t r;
            t_true(voice_query_parse(g_fx_413, n4, &r) != APP_OK ||
                   r.kind != VQR_MATCHED,
                   "4xx 错误体不会被误判成 matched");
        }
    }

    return t_summary();
}
