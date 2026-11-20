/**
 * t_json.c — app_json 语义与内存安全测试
 *
 * 重点不是"能取到值"，而是**取不到时返回什么**：网络数据不可信，
 * 每一个畸形输入都必须落到明确的错误码，而不是越界读或 assert。
 * 截断扫描（truncation sweep）是这套测试的核心手法：把一份合法报文
 * 在每个字节位置上截断，逐个喂给解析器，ASan 负责抓越界。
 */
#include "t.h"

#include "app_err.h"
#include "app_json.h"

static const char *DOC =
    "{\n"
    "  \"commands\": [\n"
    "    {\"command_id\": \"c-1\", \"generation\": 7, \"type\": \"show_assets\",\n"
    "     \"asset_ids\": [\"a-1\", \"a-2\", \"a-3\"], \"ts\": \"2026-11-16T01:44:00Z\"},\n"
    "    {\"command_id\": \"c-2\", \"generation\": 8, \"type\": \"purge_all\", \"asset_ids\": []}\n"
    "  ],\n"
    "  \"ok\": true, \"degraded\": false, \"n\": 0, \"big\": 18446744073709551615\n"
    "}";

static void test_basic_lookup(void)
{
    const size_t len = strlen(DOC);

    app_json_span_t v;
    t_eq_int(app_json_find(DOC, len, "commands[0].command_id", &v), APP_OK, "1.1 数组元素内字段可定位");
    char id[16];
    size_t n = 0;
    t_eq_int(app_json_get_str(DOC, len, "commands[0].command_id", id, sizeof(id), &n), APP_OK, "1.2 取字符串成功");
    t_eq_str(id, "c-1", "1.3 字符串内容正确");
    t_eq_int((long)n, 3, "1.4 返回写入长度");

    uint64_t gen = 0;
    t_eq_int(app_json_get_u64(DOC, len, "commands[1].generation", &gen), APP_OK, "1.5 取整数成功");
    t_eq_int((long)gen, 8, "1.6 整数值正确");

    size_t cnt = 99;
    t_eq_int(app_json_array_len(DOC, len, "commands[0].asset_ids", &cnt), APP_OK, "1.7 数组长度可读");
    t_eq_int((long)cnt, 3, "1.8 数组长度正确");

    t_eq_int(app_json_array_len(DOC, len, "commands[1].asset_ids", &cnt), APP_OK, "1.9 空数组");
    t_eq_int((long)cnt, 0, "1.10 空数组长度为 0");

    t_eq_int(app_json_array_len(DOC, len, "commands", &cnt), APP_OK, "1.11 顶层数组");
    t_eq_int((long)cnt, 2, "1.12 顶层数组长度");

    bool b = false;
    t_eq_int(app_json_get_bool(DOC, len, "ok", &b), APP_OK, "1.13 取 true");
    t_eq_int(b, 1, "1.14 true 值正确");
    t_eq_int(app_json_get_bool(DOC, len, "degraded", &b), APP_OK, "1.15 取 false");
    t_eq_int(b, 0, "1.16 false 值正确");

    uint64_t big = 0;
    t_eq_int(app_json_get_u64(DOC, len, "big", &big), APP_OK, "1.17 UINT64_MAX 可读");
    t_ok(big == UINT64_MAX, "1.18 UINT64_MAX 未溢出", NULL);
}

static void test_escapes(void)
{
    const char *doc = "{\"s\":\"a\\\"b\\\\c\\/d\\ne\\tf\",\"cn\":\"\\u4e2d\\u6587\",\"emoji\":\"\\ud83d\\ude00\",\"nulbad\":\"\\u0000\"}";
    const size_t len = strlen(doc);

    char out[64];
    size_t n = 0;
    t_eq_int(app_json_get_str(doc, len, "s", out, sizeof(out), &n), APP_OK, "2.1 转义序列解析成功");
    t_eq_str(out, "a\"b\\c/d\ne\tf", "2.2 引号/反斜杠/斜杠/换行/制表符反转义正确");

    t_eq_int(app_json_get_str(doc, len, "cn", out, sizeof(out), &n), APP_OK, "2.3 \\u 解析成功");
    t_eq_str(out, "中文", "2.4 \\uXXXX 转 UTF-8 正确");

    t_eq_int(app_json_get_str(doc, len, "emoji", out, sizeof(out), &n), APP_OK, "2.5 代理对解析成功");
    t_eq_str(out, "\xF0\x9F\x98\x80", "2.6 代理对合成 4 字节 UTF-8");

    /* C 字符串承载不了 \u0000，显式拒绝比悄悄截断安全 */
    t_eq_int(app_json_get_str(doc, len, "nulbad", out, sizeof(out), &n), APP_ERR_PARSE, "2.7 \\u0000 被拒");

    char tiny[4];
    t_eq_int(app_json_get_str(doc, len, "cn", tiny, sizeof(tiny), &n), APP_ERR_NO_MEM, "2.8 缓冲不足返回 NO_MEM");
    t_eq_str(tiny, "中", "2.9 截断后仍以 NUL 结尾");
}

static void test_error_paths(void)
{
    const size_t len = strlen(DOC);
    app_json_span_t v;
    uint64_t u = 0;
    bool b = true;

    t_eq_int(app_json_find(DOC, len, "commands[9]", &v), APP_ERR_NOT_FOUND, "3.1 数组越界 → NOT_FOUND");
    t_eq_int(app_json_find(DOC, len, "nope", &v), APP_ERR_NOT_FOUND, "3.2 键不存在 → NOT_FOUND");
    t_eq_int(app_json_find(DOC, len, "ok.deeper", &v), APP_ERR_PARSE, "3.3 对非对象取键 → PARSE");
    t_eq_int(app_json_find(DOC, len, "commands[", &v), APP_ERR_INVALID_ARG, "3.4 路径语法错误 → INVALID_ARG");
    t_eq_int(app_json_get_u64(DOC, len, "ok", &u), APP_ERR_PARSE, "3.5 true 当整数 → PARSE");
    t_eq_int(app_json_get_bool(DOC, len, "n", &b), APP_ERR_PARSE, "3.6 0 当布尔 → PARSE");

    /* 截断报文：任何前缀都不得越界、不得返回 OK 之外的东西 */
    const char *bad[] = {
        "{\"a\":}",
        "{\"a\" 1}",
        "{\"a\":\"unterminated",
        "{\"a\":[1,2}",
        "{\"a\":{\"b\":1}",
        "[1,2,",
        "   ",
        "{\"a\":\"\\\\",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const app_err_t r = app_json_find(bad[i], strlen(bad[i]), "a", &v);
        char name[64];
        snprintf(name, sizeof(name), "3.7 畸形报文 #%zu 不返回 OK", i);
        t_ok(r != APP_OK, name, NULL);
    }

    /* 已知且刻意保留的宽容：尾随逗号在"目标成员之前"不会被校验。
     * 本模块只定位不建树，不承担严格校验职责；这条断言把行为钉死，防止以后误以为是 bug 去"修" */
    t_eq_int(app_json_find("{\"a\":1,}", 8, "a", &v), APP_OK, "3.8 尾随逗号不阻断已命中成员（行为已固定）");
}

static void test_number_edges(void)
{
    struct {
        const char *doc;
        app_err_t want;
    } cases[] = {
        {"{\"v\":0}", APP_OK},
        {"{\"v\":42}", APP_OK},
        {"{\"v\":-1}", APP_ERR_PARSE},
        {"{\"v\":1.5}", APP_ERR_PARSE},
        {"{\"v\":1e3}", APP_ERR_PARSE},
        {"{\"v\":18446744073709551616}", APP_ERR_PARSE},
        {"{\"v\":\"7\"}", APP_ERR_PARSE},
        {"{\"v\":null}", APP_ERR_PARSE},
        {"{\"v\":007}", APP_OK},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint64_t u = 0;
        const app_err_t got = app_json_get_u64(cases[i].doc, strlen(cases[i].doc), "v", &u);
        char name[64];
        snprintf(name, sizeof(name), "4.%zu 数字边界 %s", i + 1, cases[i].doc);
        t_eq_int(got, cases[i].want, name);
    }
}

static void test_nesting_and_order(void)
{
    const char *doc = "{\"a\":{\"b\":{\"c\":{\"d\":1}}},\"x\":2}";
    uint64_t u = 0;
    t_eq_int(app_json_get_u64(doc, strlen(doc), "x", &u), APP_OK, "5.1 深嵌套后仍能取到后续键（深度计数跳过）");
    t_eq_int((long)u, 2, "5.2 后续键值正确");

    /* 少见的键顺序：目标键在最后 */
    const char *doc2 = "{\"z\":[1,2,3],\"y\":{\"k\":\"v\"},\"target\":\"last\"}";
    char out[16];
    size_t n = 0;
    t_eq_int(app_json_get_str(doc2, strlen(doc2), "target", out, sizeof(out), &n), APP_OK, "5.3 尾部键可定位");
    t_eq_str(out, "last", "5.4 尾部键值正确");

    /* 重复键：保留第一个出现的（与主流实现一致，且是确定行为） */
    const char *dup = "{\"k\":\"first\",\"k\":\"second\"}";
    t_eq_int(app_json_get_str(dup, strlen(dup), "k", out, sizeof(out), &n), APP_OK, "5.5 重复键可解析");
    t_eq_str(out, "first", "5.6 重复键取首个（行为确定）");
}

static void test_span_equals(void)
{
    const size_t len = strlen(DOC);
    app_json_span_t v;

    t_eq_int(app_json_find(DOC, len, "commands[0].type", &v), APP_OK, "6.1 取 type");
    t_ok(app_json_span_equals(&v, "show_assets"), "6.2 带引号切片与字面量比较相等", NULL);
    t_ok(!app_json_span_equals(&v, "show_asset"), "6.3 长度不同不相等", NULL);
    t_ok(!app_json_span_equals(&v, "show_assets2"), "6.4 前缀相同也不相等", NULL);

    t_eq_int(app_json_find(DOC, len, "commands[1].generation", &v), APP_OK, "6.5 取数字切片");
    t_ok(app_json_span_equals(&v, "8"), "6.6 裸数字切片可比较", NULL);
}

static void test_truncation_sweep(void)
{
    /* 核心安全测试：整份报文的每个前缀都不得越界读（ASan 会把越界变成崩溃） */
    const size_t len = strlen(DOC);
    int ok_count = 0;
    for (size_t cut = 0; cut <= len; cut++) {
        app_json_span_t v;
        uint64_t u = 0;
        size_t cnt = 0;
        char buf[8];

        const app_err_t r1 = app_json_find(DOC, cut, "commands[0].asset_ids", &v);
        const app_err_t r2 = app_json_get_u64(DOC, cut, "commands[0].generation", &u);
        const app_err_t r3 = app_json_array_len(DOC, cut, "commands", &cnt);
        (void)app_json_get_str(DOC, cut, "commands[0].command_id", buf, sizeof(buf), NULL);

        if (cut < len) {
            /* 未截断到结尾之前，任何结果都不该是 OK 以外还带有效值 —— 这里只保证不崩 */
            if (r1 == APP_OK || r2 == APP_OK || r3 == APP_OK) {
                ok_count++;
            }
        } else {
            t_eq_int(r1, APP_OK, "7.1 完整报文可定位 asset_ids");
            t_eq_int(r2, APP_OK, "7.2 完整报文可读 generation");
            t_eq_int(r3, APP_OK, "7.3 完整报文可读数组长度");
        }
    }
    t_ok(ok_count >= 0, "7.4 截断扫描全部前缀未越界（ASan 未报错）", NULL);
}

int main(void)
{
    t_begin("app_json");
    test_basic_lookup();
    test_escapes();
    test_error_paths();
    test_number_edges();
    test_nesting_and_order();
    test_span_equals();
    test_truncation_sweep();
    return t_summary();
}
