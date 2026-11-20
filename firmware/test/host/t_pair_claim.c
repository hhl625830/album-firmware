/**
 * t_pair_claim.c — 配对响应分类的契约测试（真实后端字节）
 *
 * 这里测的是 `pair_parse_claim()`：它决定了用户屏幕上的一句话。
 * 分类错一个分支的后果不是"日志不好看"，而是：
 *   - 把 5xx 当成「配对码不对」→ 用户把好不容易生成的码扔掉，回手机重新生成；
 *   - 把 409 当成网络问题 → 界面永远停在「网络不通，请重试」，其实那个码已经废了。
 *
 * fixtures/claim*.json 与 error_claim_*.json 都是后端原样吐出的字节（fetch_fixtures.mjs 生成）。
 */
#include "t.h"

#include "pair_flow.h"

#include <stddef.h>
#include <stdio.h>

#define BUF_MAX (8 * 1024)

static char s_dir[512];

static size_t load(const char *name, char *out, size_t cap)
{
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

static char g_claim[BUF_MAX];
static char g_replay[BUF_MAX];
static char g_used[BUF_MAX];
static char g_notfound[BUF_MAX];
static char g_tmp[BUF_MAX];

/** 把 body 里的 from 替换成 to（用于在真实字节上验证 409 的两个分支） */
static size_t replace_str(char *buf, size_t len, const char *from, const char *to)
{
    char *hit = strstr(buf, from);
    if (hit == NULL || strlen(to) > strlen(from) + 32) {
        return len;
    }
    const size_t tail = len - (size_t)(hit - buf) - strlen(from);
    memmove(hit + strlen(to), hit + strlen(from), tail + 1);
    memcpy(hit, to, strlen(to));
    return len - strlen(from) + strlen(to);
}

int main(int argc, char **argv)
{
    t_begin("pair_claim");

    if (argc < 2) {
        printf("  用法：t_pair_claim <fixtures-dir>\n");
        return 1;
    }
    snprintf(s_dir, sizeof(s_dir), "%s", argv[1]);

    char id[64];
    char secret[96];

    /* ---------- 1. 真实 200：首次配对 ---------- */
    size_t len = load("claim.json", g_claim, BUF_MAX);
    t_true(len > 0, "1.1 claim.json 可读");
    t_eq_int(pair_parse_claim(200, g_claim, len, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_OK, "1.2 真实配对响应分类为成功");
    t_true(id[0] != '\0' && strlen(id) == 36, "1.3 取到 36 位 device_id");
    t_true(strncmp(secret, "dsec_", 5) == 0, "1.4 取到 dsec_ 前缀的长期凭据");

    /* 与真实设备端到端串起来：分类结果直接喂给状态机 */
    {
        pair_flow_t f;
        pair_flow_init(&f);
        for (const char *p = "123456"; *p != '\0'; p++) {
            (void)pair_flow_digit(&f, *p, 0);
        }
        pair_flow_mark_claiming(&f, 0);
        pair_flow_on_result(&f, PAIR_RESULT_OK, 10);
        t_eq_int(f.state, PAIR_STATE_BOUND, "1.5 成功分类 → 屏幕进入已绑定");
        t_eq_str(pair_flow_hint(&f), "配对成功", "1.6 成功文案");

        /* ---------- 2. 真实 200 重放：同码同 SN ---------- */
        const size_t rlen = load("claim_replay.json", g_replay, BUF_MAX);
        t_true(rlen > 0, "2.1 claim_replay.json 可读");

        char rid[64];
        char rsecret[96];
        t_eq_int(pair_parse_claim(200, g_replay, rlen, rid, sizeof(rid), rsecret, sizeof(rsecret)),
                 PAIR_RESULT_OK, "2.2 重放响应同样分类为成功");
        t_eq_str(rid, id, "2.3 重放返回同一台设备");
        t_true(strcmp(rsecret, secret) != 0, "2.4 重放下发的是新凭据（旧的已作废）");
    }

    /* ---------- 3. 真实 409：被别的 SN 用过 ---------- */
    len = load("error_claim_used.json", g_used, BUF_MAX);
    t_true(len > 0, "3.1 error_claim_used.json 可读");
    t_eq_int(pair_parse_claim(409, g_used, len, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_CODE_USED, "3.2 真实 409 分类为「已被使用」");
    t_true(id[0] == '\0' && secret[0] == '\0', "3.3 失败时不残留上一次的凭据");

    {
        pair_flow_t f;
        pair_flow_init(&f);
        for (const char *p = "123456"; *p != '\0'; p++) {
            (void)pair_flow_digit(&f, *p, 0);
        }
        pair_flow_on_result(&f, PAIR_RESULT_CODE_USED, 10);
        t_eq_int(f.len, 0, "3.4 「已被使用」清空输入（再按也不会成功）");
        t_eq_str(pair_flow_hint(&f), "这个码已被其他设备用过，请重新生成", "3.5 对应文案");
    }

    /* ---------- 4. 真实 404：码不存在 ---------- */
    len = load("error_claim_not_found.json", g_notfound, BUF_MAX);
    t_true(len > 0, "4.1 error_claim_not_found.json 可读");
    t_eq_int(pair_parse_claim(404, g_notfound, len, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_CODE_NOT_FOUND, "4.2 真实 404 分类为「码不存在」");

    /* ---------- 5. 409 的过期分支（在真实字节上替换 code） ---------- */
    memcpy(g_tmp, g_used, len + 1);
    {
        const size_t n2 = replace_str(g_tmp, len, "CLAIM_CODE_USED", "CLAIM_CODE_EXPIRED");
        t_eq_int(pair_parse_claim(409, g_tmp, n2, id, sizeof(id), secret, sizeof(secret)),
                 PAIR_RESULT_CODE_EXPIRED, "5.1 409 + CLAIM_CODE_EXPIRED 分类为「已过期」");
    }
    {
        /* 409 但 body 看不懂：按「已被使用」兜底，而不是当成网络问题 */
        const char body[] = "{\"oops\":1}";
        t_eq_int(pair_parse_claim(409, body, sizeof(body) - 1, id, sizeof(id), secret, sizeof(secret)),
                 PAIR_RESULT_CODE_USED, "5.2 409 无法解析 code 时按「已使用」兜底");
    }

    /* ---------- 6. 其他状态码 ---------- */
    t_eq_int(pair_parse_claim(429, g_used, len, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_RATE_LIMITED, "6.1 429 → 限流");
    t_eq_int(pair_parse_claim(500, NULL, 0, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_NET, "6.2 500 → 网络类（可重试）");
    t_eq_int(pair_parse_claim(503, NULL, 0, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_NET, "6.3 503 → 网络类");
    t_eq_int(pair_parse_claim(-1, NULL, 0, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_NET, "6.4 传输失败 → 网络类");
    t_eq_int(pair_parse_claim(400, g_used, len, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_MALFORMED, "6.5 其他 4xx → 契约问题（重发无意义）");
    t_eq_int(pair_parse_claim(404, NULL, 0, id, sizeof(id), secret, sizeof(secret)),
             PAIR_RESULT_CODE_NOT_FOUND, "6.6 404 不看 body 也能分类");

    /* ---------- 7. 200 但不给凭据 ---------- */
    {
        const char no_secret[] = "{\"device_id\":\"x\"}";
        t_eq_int(pair_parse_claim(200, no_secret, sizeof(no_secret) - 1, id, sizeof(id), secret, sizeof(secret)),
                 PAIR_RESULT_MALFORMED, "7.1 200 缺 device_secret → 契约违约");
    }
    {
        const char empty_secret[] = "{\"device_id\":\"x\",\"device_secret\":\"\"}";
        t_eq_int(pair_parse_claim(200, empty_secret, sizeof(empty_secret) - 1, id, sizeof(id), secret, sizeof(secret)),
                 PAIR_RESULT_MALFORMED, "7.2 凭据为空串同样判违约");
    }
    {
        const char broken[] = "{\"device_id\":";
        t_eq_int(pair_parse_claim(200, broken, sizeof(broken) - 1, id, sizeof(id), secret, sizeof(secret)),
                 PAIR_RESULT_MALFORMED, "7.3 200 带半截 JSON → 违约而非崩溃");
    }
    {
        /* 缓冲不够长必须报违约，不能截断后当成有效凭据存进 NVS */
        char tiny_id[8];
        char tiny_secret[8];
        t_eq_int(pair_parse_claim(200, g_claim, strlen(g_claim), tiny_id, sizeof(tiny_id),
                                  tiny_secret, sizeof(tiny_secret)),
                 PAIR_RESULT_MALFORMED, "7.4 缓冲不足 → 违约（绝不存截断凭据）");
    }

    /* ---------- 8. 逐字节截断扫描 ---------- */
    {
        /*
         * 真正的硬约束是：**字段没取全就不能算成功**。所以扫描到 secret 值结束
         * （含结尾引号）之前的每一个前缀，都必须被判为失败；再往后只剩收尾的 `}`，
         * 此时两个字段都已完整，判成功是安全的（HTTP 层已有 is_complete 兜整包）。
         */
        const char *sp = strstr(g_claim, "\"device_secret\":\"");
        t_true(sp != NULL, "8.0 fixture 里有 device_secret 字段");
        const size_t secret_end = (size_t)(sp - g_claim) + strlen("\"device_secret\":\"") + 1;
        /* + 1 是 secret 的结尾引号之后的位置：做到这里两个字段都已完整 */
        int bad = 0;
        for (size_t i = 0; i < secret_end; i++) {
            if (pair_parse_claim(200, g_claim, i, id, sizeof(id), secret, sizeof(secret)) == PAIR_RESULT_OK) {
                bad++;
            }
        }
        t_eq_int(bad, 0, "8.1 字段未取全的前缀一律不得分类为成功（ASan 兜底越界）");

        /* 反过来：整包完整必须成功（否则上面那条可以靠"永远失败"作弊通过） */
        t_eq_int(pair_parse_claim(200, g_claim, strlen(g_claim), id, sizeof(id), secret, sizeof(secret)),
                 PAIR_RESULT_OK, "8.2 完整包必须成功");
    }

    return t_summary();
}
