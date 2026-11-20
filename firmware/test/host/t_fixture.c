/**
 * t_fixture.c — 用真实后端响应做契约测试（不需要硬件）
 *
 * fixtures/ 里的每个文件都是后端**原样吐出的字节**（fetch_fixtures.mjs 生成）。
 * 这里断言三件事：
 *   1. 固件解析器读得懂真实响应（字段名/类型/嵌套都对得上）；
 *   2. 跨响应的硬约束成立（202 回的 command_id 必须等于 pending 里那条）；
 *   3. 每个前缀被截断时都不越界（ASan 兜底）——真机上收到的永远是半包。
 */
#include "t.h"

#include "app_err.h"
#include "app_json.h"
#include "cmd_gate.h"
#include "ota_manifest.h"

#include <stdio.h>
#include <string.h>

#define BUF_MAX (64 * 1024)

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

static char g_pending[BUF_MAX];
static char g_ack[BUF_MAX];
static char g_dl[BUF_MAX];
static char g_empty[BUF_MAX];
static char g_err[BUF_MAX];
static char g_disp[BUF_MAX];
static char g_ticket[BUF_MAX];
static char g_token[BUF_MAX];
static char g_claim[BUF_MAX];
static char g_ota[BUF_MAX];
static char g_ota_https[BUF_MAX];

static void test_pending(void)
{
    const size_t len = load("pending.json", g_pending, BUF_MAX);
    t_ok(len > 0, "1.1 pending.json 可读", NULL);
    if (len == 0) {
        return;
    }

    size_t n = 0;
    t_eq_int(app_json_array_len(g_pending, len, "commands", &n), APP_OK, "1.2 commands 是数组");
    t_eq_int((long)n, 1, "1.3 下发 1 条命令");

    char id[64];
    size_t id_len = 0;
    t_eq_int(app_json_get_str(g_pending, len, "commands[0].command_id", id, sizeof(id), &id_len), APP_OK,
             "1.4 command_id 可读");
    t_eq_int((long)id_len, 36, "1.5 command_id 是 uuid（36 字符，未超 CMD_GATE_ID_MAX）");

    uint64_t gen = 0;
    t_eq_int(app_json_get_u64(g_pending, len, "commands[0].generation", &gen), APP_OK, "1.6 generation 可读");
    t_eq_int((long)gen, 1, "1.7 首条命令 generation=1");

    app_json_span_t type;
    t_eq_int(app_json_find(g_pending, len, "commands[0].type", &type), APP_OK, "1.8 type 可定位");
    t_ok(app_json_span_equals(&type, "show_assets"), "1.9 type 为 show_assets", NULL);

    size_t assets = 0;
    t_eq_int(app_json_array_len(g_pending, len, "commands[0].asset_ids", &assets), APP_OK, "1.10 asset_ids 是数组");
    t_eq_int((long)assets, 1, "1.11 下发 1 张照片");

    char asset[64];
    t_eq_int(app_json_get_str(g_pending, len, "commands[0].asset_ids[0]", asset, sizeof(asset), NULL), APP_OK,
             "1.12 asset_ids[0] 可读");
    t_eq_int((long)strlen(asset), 36, "1.13 asset_id 是 uuid");

    app_json_span_t policy;
    t_eq_int(app_json_find(g_pending, len, "commands[0].display_policy", &policy), APP_OK, "1.14 display_policy 存在");
    t_ok(app_json_span_equals(&policy, "single"), "1.15 本期只支持 single", NULL);

    char ts[40];
    t_eq_int(app_json_get_str(g_pending, len, "commands[0].ts", ts, sizeof(ts), NULL), APP_OK, "1.16 ts 可读");
    t_ok(strlen(ts) >= 20, "1.17 ts 是 ISO 时间串", NULL);

    /* 固件真正要做的第一件事：把这条真实命令过闸 */
    cmd_gate_reset();
    t_eq_int(cmd_gate_admit(gen, id), CMD_GATE_ACCEPT, "1.18 真实命令通过准入闸门");
    t_eq_int(cmd_gate_admit(gen, id), CMD_GATE_DUP, "1.19 重投同一真实命令被去重");
}

static void test_cross_response(void)
{
    const size_t len_p = strlen(g_pending);
    const size_t len_d = load("display_202.json", g_disp, BUF_MAX);
    const size_t len_dl = load("download_url.json", g_dl, BUF_MAX);

    char pending_cmd[64] = {0};
    char disp_cmd[64] = {0};
    (void)app_json_get_str(g_pending, len_p, "commands[0].command_id", pending_cmd, sizeof(pending_cmd), NULL);
    t_eq_int(app_json_get_str(g_disp, len_d, "command_id", disp_cmd, sizeof(disp_cmd), NULL), APP_OK,
             "2.1 202 响应含 command_id");
    t_eq_str(disp_cmd, pending_cmd, "2.2 202 的 command_id 与 pending 里那条一致（硬约束）");

    bool accepted = false;
    t_eq_int(app_json_get_bool(g_disp, len_d, "accepted", &accepted), APP_OK, "2.3 accepted 可读");
    t_eq_int(accepted, 1, "2.4 受理标记为真");

    /* device_online 缺失时必须能识别出来（固件不能默认 true） */
    bool online = true;
    t_eq_int(app_json_get_bool(g_disp, len_d, "device_online", &online), APP_OK, "2.5 device_online 存在");
    t_eq_int(online, 0, "2.6 设备未心跳时 device_online=false（离线也受理）");

    char pending_asset[64] = {0};
    char dl_asset[64] = {0};
    (void)app_json_get_str(g_pending, len_p, "commands[0].asset_ids[0]", pending_asset, sizeof(pending_asset), NULL);
    t_eq_int(app_json_get_str(g_dl, len_dl, "asset_id", dl_asset, sizeof(dl_asset), NULL), APP_OK,
             "2.7 下载凭证含 asset_id");
    t_eq_str(dl_asset, pending_asset, "2.8 下载凭证的 asset_id 与命令一致");

    app_json_span_t layer;
    t_eq_int(app_json_find(g_dl, len_dl, "layer", &layer), APP_OK, "2.9 layer 可定位");
    t_ok(app_json_span_equals(&layer, "L1"), "2.10 取的是 L1（相框只显示 L1）", NULL);

    char url[512];
    size_t url_len = 0;
    t_eq_int(app_json_get_str(g_dl, len_dl, "url", url, sizeof(url), &url_len), APP_OK, "2.11 url 可读");
    t_ok(url_len > 20 && strncmp(url, "http", 4) == 0, "2.12 url 是完整签名地址", NULL);
    t_ok(url_len < sizeof(url) - 1, "2.13 url 未超固件缓冲（APP_NET_TICKET_URL_MAX=512）", NULL);

    uint64_t ttl = 0;
    t_eq_int(app_json_get_u64(g_dl, len_dl, "expires_in", &ttl), APP_OK, "2.14 expires_in 可读");
    t_ok(ttl > 0 && ttl <= 900, "2.15 凭证 ≤15min（§4.2）", NULL);
}

static void test_ack_and_empty(void)
{
    const size_t len_a = load("ack.json", g_ack, BUF_MAX);
    bool acked = false;
    t_eq_int(app_json_get_bool(g_ack, len_a, "acked", &acked), APP_OK, "3.1 ack 响应含 acked");
    t_eq_int(acked, 1, "3.2 ack 成功");

    uint64_t gen = 0;
    t_eq_int(app_json_get_u64(g_ack, len_a, "generation", &gen), APP_OK, "3.3 ack 回带 generation");
    t_eq_int((long)gen, 1, "3.4 ack generation 与命令一致");

    const size_t len_e = load("pending_empty.json", g_empty, BUF_MAX);
    size_t n = 99;
    t_eq_int(app_json_array_len(g_empty, len_e, "commands", &n), APP_OK, "3.5 空 pending 可解析");
    t_eq_int((long)n, 0, "3.6 无待执行命令时数组为空（不是缺字段）");
}

static void test_error_body(void)
{
    const size_t len = load("error_unbound.json", g_err, BUF_MAX);

    char code[64];
    t_eq_int(app_json_get_str(g_err, len, "code", code, sizeof(code), NULL), APP_OK, "4.1 错误体含 code");
    t_eq_str(code, "DEVICE_NOT_FOUND", "4.2 解绑后取命令的错误码（固件据此清缓存）");

    char msg[128];
    size_t msg_len = 0;
    t_eq_int(app_json_get_str(g_err, len, "message", msg, sizeof(msg), &msg_len), APP_OK, "4.3 错误体含 message");
    t_ok(msg_len > 0, "4.4 message 非空", NULL);

    char trace[64];
    t_eq_int(app_json_get_str(g_err, len, "trace_id", trace, sizeof(trace), NULL), APP_OK, "4.5 错误体含 trace_id（可回传排障）");
}

static void test_claim_and_token(void)
{
    const size_t len_c = load("claim.json", g_claim, BUF_MAX);
    char secret[128];
    size_t n = 0;
    t_eq_int(app_json_get_str(g_claim, len_c, "device_secret", secret, sizeof(secret), &n), APP_OK,
             "5.1 绑定响应含 device_secret");
    t_ok(n > 40 && strncmp(secret, "dsec_", 5) == 0, "5.2 device_secret 带前缀（便于日志区分）", NULL);

    uint64_t exp = 0;
    t_eq_int(app_json_get_u64(g_claim, len_c, "expires_in", &exp), APP_OK, "5.3 绑定的令牌 TTL 可读");
    t_ok(exp == 86400, "5.4 设备令牌 24h（所以必须靠 secret 续）", NULL);

    const size_t len_t = load("token.json", g_token, BUF_MAX);
    char tok[512];
    size_t tok_len = 0;
    t_eq_int(app_json_get_str(g_token, len_t, "token", tok, sizeof(tok), &tok_len), APP_OK, "5.5 换令牌响应含 token");
    t_ok(tok_len > 40, "5.6 token 长度合理", NULL);
    t_eq_int(app_json_get_u64(g_token, len_t, "expires_in", &exp), APP_OK, "5.7 换来的令牌 TTL 可读");
    t_ok(exp == 86400, "5.8 换来的令牌仍是 24h", NULL);
}

static void test_ticket(void)
{
    const size_t len = load("ticket.json", g_ticket, BUF_MAX);
    size_t n = 0;
    t_eq_int(app_json_array_len(g_ticket, len, "puts", &n), APP_OK, "6.1 puts 是数组");
    t_eq_int((long)n, 3, "6.2 三层各一条 PUT");

    char layer[8];
    t_eq_int(app_json_get_str(g_ticket, len, "puts[0].layer", layer, sizeof(layer), NULL), APP_OK, "6.3 puts[0] 带 layer");

    char url[512];
    t_eq_int(app_json_get_str(g_ticket, len, "puts[2].url", url, sizeof(url), NULL), APP_OK, "6.4 puts[2] 带 url");

    char ct[64];
    size_t ct_len = 0;
    /* 键名实测是 "Content-Type"（大写），固件必须按票面原样取出再交给 HTTP 客户端，
     * 自己改写大小写会让签名覆盖的值与发送值不一致 */
    t_eq_int(app_json_get_str(g_ticket, len, "puts[0].headers.Content-Type", ct, sizeof(ct), &ct_len), APP_OK,
             "6.5 票面下发 Content-Type（必须原样使用，否则签名不符）");
    t_ok(ct_len > 0, "6.6 content-type 非空", NULL);

    bool deduped = true;
    t_eq_int(app_json_get_bool(g_ticket, len, "deduped", &deduped), APP_OK, "6.7 deduped 可读");
    t_eq_int(deduped, 0, "6.8 首次上传不去重");
}

/** 真机收到的永远是半包/残包：每个前缀都不得越界，也不得整段崩 */
static void test_truncation_on_real_bytes(void)
{
    const size_t len = strlen(g_pending);
    int bad = 0;
    const char *paths[] = {"commands[0].command_id", "commands[0].generation", "commands[0].asset_ids[0]"};

    for (size_t cut = 0; cut <= len; cut++) {
        for (size_t i = 0; i < 3; i++) {
            app_json_span_t v;
            const app_err_t r = app_json_find(g_pending, cut, paths[i], &v);
            if (r != APP_OK && r != APP_ERR_NOT_FOUND && r != APP_ERR_PARSE) {
                bad++;
            }
            if (r == APP_OK && v.end < v.begin) {
                bad++; /* 切片方向错误说明定位逻辑坏了 */
            }
            if (r == APP_OK && (v.end > g_pending + cut || v.begin < g_pending)) {
                bad++; /* 切片越出本次输入范围 = 越界读 */
            }
        }
        size_t n = 0;
        (void)app_json_array_len(g_pending, cut, "commands", &n);
    }

    t_eq_int(bad, 0, "7.1 真实报文逐字节截断扫描：无越界、无非法切片");
    t_ok(1, "7.2 ASan/UBSan 在整个扫描过程中未报告（否则进程已崩）", NULL);
}

/**
 * 把 JSON 里第一处 "http://" 换成 "https://"。
 *
 * 本机联调没有 TLS，服务端给出的下载地址是明文 http。固件拒绝它是**正确行为**
 * （见下），但那样就测不到「字段名对不对」。所以这里只改协议这 7 个字节，
 * 其余每个字节仍然是后端吐出来的，字段改名会立刻让用例变红。
 */
static size_t force_https(const char *src, size_t len, char *dst, size_t cap)
{
    const char *hit = strstr(src, "http://");
    if (hit == NULL || len + 1 >= cap) {
        return 0;
    }
    const size_t at = (size_t)(hit - src);
    memcpy(dst, src, at);
    memcpy(dst + at, "https://", 8);
    memcpy(dst + at + 8, src + at + 7, len - at - 7);
    const size_t out = len + 1;
    dst[out] = '\0';
    return out;
}

static void test_ota_manifest(void)
{
    const size_t len = load("ota_manifest.json", g_ota, BUF_MAX);
    t_ok(len > 0, "8.1 ota_manifest.json 可读", NULL);
    if (len == 0) {
        return;
    }

    ota_manifest_t m;

    /*
     * 原样字节：下载地址是 http。必须拒绝 —— 明文 OTA 等于把"往设备里写什么"
     * 交给同网段任何人，而清单本身也是明文下来的，sha256 拦不住改清单的人。
     */
    memset(&m, 0, sizeof(m));
    t_eq_int(ota_manifest_parse(g_ota, len, &m), APP_ERR_PARSE,
             "8.2 明文 http 的清单被拒");
    t_eq_int((long)m.version_code, 0, "8.3 被拒后不留半成品（version_code 归零）");
    t_eq_int((long)m.size, 0, "8.4 被拒后 size 归零（不能拿 0 去开始下载）");

    const size_t hlen = force_https(g_ota, len, g_ota_https, BUF_MAX);
    t_ok(hlen > len, "8.5 https 版本构造成功", NULL);
    if (hlen == 0) {
        return;
    }

    memset(&m, 0, sizeof(m));
    t_eq_int(ota_manifest_parse(g_ota_https, hlen, &m), APP_OK,
             "8.6 后端真实字节（仅换协议）解析通过 —— 字段名与嵌套对得上");

    /* 这几个值由 fetch_fixtures.mjs 写死在发布请求里，后端改字段或改类型立刻红 */
    t_eq_int((long)m.version_code, 900, "8.7 version_code = 900");
    t_eq_str(m.version, "9.0.0", "8.8 version 展示串");
    t_eq_int((long)m.size, 2052, "8.9 size = fakeLayer 的 4 + 2048 字节");
    t_eq_int((long)strlen(m.sha256), 64, "8.10 sha256 是 64 位 hex");
    t_eq_int((long)strncmp(m.url, "https://", 8), 0, "8.11 url 归一为 https");
    t_ok(strstr(m.url, "key=fw") != NULL, "8.12 url 指向 fw/ 下的对象", m.url);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("用法：t_fixture <fixtures 目录>\n");
        return 2;
    }
    snprintf(s_dir, sizeof(s_dir), "%s", argv[1]);

    t_begin("协议契约（真实后端 fixture）");
    test_pending();
    test_cross_response();
    test_ack_and_empty();
    test_error_body();
    test_claim_and_token();
    test_ticket();
    test_ota_manifest();
    test_truncation_on_real_bytes();
    return t_summary();
}
