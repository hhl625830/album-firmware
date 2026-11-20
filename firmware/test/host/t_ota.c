/**
 * t_ota.c — 升级清单解析 / 判定 / 分片状态机 / 开机确认（host，ASan）
 *
 * 重点不是"能不能升"，而是四种只在现场偶遇的事故：
 *   服务端忽略 Range 回 200（已写内容必须作废）
 *   进度条倒退（续传重开）
 *   摘要校验晚于 esp_ota_end（分区已被标可启动）
 *   开机确认时机（Wi-Fi 坏的固件被确认 / 断网家庭永远回滚）
 */
#include <string.h>

#include "ota_manifest.h"
#include "ota_sm.h"
#include "t.h"

#define SHA_A "a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3d4e5f60718293a4b5c6d7e8f90"
#define SHA_UPPER "A1B2C3D4E5F60718293A4B5C6D7E8F90A1B2C3D4E5F60718293A4B5C6D7E8F90"

/** 测试里的"一片"刻意取小值：让 3000 字节走 3 片，片边界与进度才好算 */
#define TEST_CHUNK 1000U

/* 状态机用的小镜像：清单声明的 size 必须与假数据等长，否则端口永远给不满一片 */
static const char *k_sm_json =
    "{\"version_code\":42,\"size\":3000,\"version\":\"1.4.2\","
    "\"sha256\":\"" SHA_A "\","
    "\"url\":\"https://cdn.example.com/fw/album-1.4.2.bin\"}";

static const char *k_good_json =
    "{\"version_code\":42,\"size\":1183744,\"version\":\"1.4.2\","
    "\"sha256\":\"" SHA_A "\","
    "\"url\":\"https://cdn.example.com/fw/album-1.4.2.bin\"}";

/* ================================================================ 假端口 */

typedef struct {
    const char *manifest_json; /* NULL = 端口返回 FATAL（204 已是最新） */
    ota_result_t manifest_res;
    ota_result_t begin_res;
    ota_result_t chunk_res;
    uint32_t     chunk_seq;    /* 每次调用自增，用来断言调用次数 */
    const uint8_t *data;
    uint32_t     data_len;
    ota_result_t write_res;
    ota_result_t digest_res;
    ota_result_t finish_res;
    char         digest_out[OTA_SHA256_HEX + 1];
    /* 计时：每次调用把 last_* 更新，测试据此断言"有没有偷偷多取一片" */
    uint32_t     begins, aborts, writes, finishes, digests;
    uint32_t     emitted_avail, emitted_ready, emitted_fail, last_pct, pct_count;
    uint32_t     last_fail_sig;
    uint32_t     want_seen;   /* 最近一次 chunk 请求的 want */
    uint32_t     off_seen;    /* 最近一次 chunk 请求的 offset */
} fake_t;

static ota_result_t f_manifest(void *user, ota_manifest_t *out)
{
    fake_t *f = (fake_t *)user;
    if (f->manifest_res != OTA_RES_OK) {
        return f->manifest_res;
    }
    const app_err_t err = ota_manifest_parse(f->manifest_json, strlen(f->manifest_json), out);
    /* 端口层的映射：清单解析不过 = 对方配置错了，重试没有意义 → FATAL */
    return (err == APP_OK) ? OTA_RES_OK : OTA_RES_FATAL;
}

static ota_result_t f_begin(void *user)
{
    ((fake_t *)user)->begins++;
    return ((fake_t *)user)->begin_res;
}

static ota_result_t f_chunk(void *user, uint32_t offset, uint32_t want, ota_chunk_t *out)
{
    fake_t *f = (fake_t *)user;
    f->chunk_seq++;
    f->off_seen = offset;
    f->want_seen = want;
    if (f->chunk_res != OTA_RES_OK) {
        return f->chunk_res;
    }
    /* 每片 1000 字节，便于用小数算清片数 */
    uint32_t remain = (offset < f->data_len) ? (f->data_len - offset) : 0U;
    uint32_t n = (remain < want) ? remain : want;
    out->buf = f->data + offset;
    out->len = n;
    return OTA_RES_OK;
}

static ota_result_t f_write(void *user, const uint8_t *buf, uint32_t len)
{
    fake_t *f = (fake_t *)user;
    (void)buf;
    (void)len;
    f->writes++;
    return f->write_res;
}

static ota_result_t f_digest(void *user, char out[OTA_SHA256_HEX + 1])
{
    fake_t *f = (fake_t *)user;
    f->digests++;
    if (f->digest_res != OTA_RES_OK) {
        return f->digest_res;
    }
    memcpy(out, f->digest_out, OTA_SHA256_HEX + 1);
    return OTA_RES_OK;
}

static ota_result_t f_finish(void *user)
{
    fake_t *f = (fake_t *)user;
    f->finishes++;
    return f->finish_res;
}

static void f_abort(void *user)
{
    ((fake_t *)user)->aborts++;
}

static void f_emit(void *user, ota_signal_t sig, uint32_t value)
{
    fake_t *f = (fake_t *)user;
    switch (sig) {
    case OTA_SIG_AVAILABLE: f->emitted_avail++; break;
    case OTA_SIG_READY:     f->emitted_ready++; break;
    case OTA_SIG_FAILED:    f->emitted_fail++; f->last_fail_sig = value; break;
    case OTA_SIG_PROGRESS:  f->pct_count++; f->last_pct = value; break;
    default: break;
    }
}

/* ================================================================ 工具 */

static void fake_reset(fake_t *f, const char *json)
{
    memset(f, 0, sizeof(*f));
    f->manifest_json = json;
    f->manifest_res = OTA_RES_OK;
    f->begin_res = OTA_RES_OK;
    f->chunk_res = OTA_RES_OK;
    f->write_res = OTA_RES_OK;
    f->digest_res = OTA_RES_OK;
    f->finish_res = OTA_RES_OK;
    memcpy(f->digest_out, SHA_A, OTA_SHA256_HEX + 1);
}

static ota_ports_t fake_ports(fake_t *f)
{
    ota_ports_t p;
    memset(&p, 0, sizeof(p));
    p.user = f;
    p.manifest = f_manifest;
    p.begin = f_begin;
    p.chunk = f_chunk;
    p.write = f_write;
    p.digest = f_digest;
    p.finish = f_finish;
    p.abort = f_abort;
    p.emit = f_emit;
    return p;
}

/**
 * 驱动状态机跑一步：取动作 → 调端口 → 交结果。
 * 返回动作，便于测试断言"这一步该干什么"。
 */
static ota_action_t step(ota_sm_t *sm, ota_ports_t *p, uint32_t now)
{
    uint32_t sleep_ms = 0;
    const ota_action_t act = ota_sm_next(sm, now, &sleep_ms);
    ota_result_t res = OTA_RES_OK;

    switch (act) {
    case OTA_ACT_MANIFEST: res = p->manifest(p->user, &sm->m); break;
    case OTA_ACT_BEGIN:    res = p->begin(p->user); break;
    case OTA_ACT_CHUNK:    res = p->chunk(p->user, sm->written,
                                          (sm->m.size - sm->written < TEST_CHUNK)
                                              ? (sm->m.size - sm->written)
                                              : TEST_CHUNK,
                                          &sm->chunk);
        break;
    case OTA_ACT_WRITE:    res = p->write(p->user, sm->chunk.buf, sm->chunk.len); break;
    case OTA_ACT_DIGEST:   res = p->digest(p->user, sm->digest_hex); break;
    case OTA_ACT_FINISH:   res = p->finish(p->user); break;
    case OTA_ACT_ABORT:    p->abort(p->user); res = OTA_RES_OK; break;
    case OTA_ACT_WAIT:
    case OTA_ACT_READY:
    default:               return act;
    }
    ota_sm_result(sm, now, res);
    return act;
}

/** 跑到 IDLE/READY 或动作数超限；返回最后动作 */
static ota_action_t run(ota_sm_t *sm, ota_ports_t *p, uint32_t now, int max_steps)
{
    ota_action_t act = OTA_ACT_WAIT;
    for (int i = 0; i < max_steps; i++) {
        act = step(sm, p, now);
        if (act == OTA_ACT_WAIT || act == OTA_ACT_READY) {
            return act;
        }
    }
    return act;
}

static uint8_t s_data[3000];

int main(void)
{
    static ota_sm_t sm;
    static fake_t f;
    ota_ports_t p;

    for (size_t i = 0; i < sizeof(s_data); i++) {
        s_data[i] = (uint8_t)(i & 0xFFU);
    }

    /* ============================================================ 1. 清单解析 */
    t_begin("ota_manifest");
    {
        ota_manifest_t m;
        t_eq_int(ota_manifest_parse(k_good_json, strlen(k_good_json), &m), APP_OK, "正常清单通过");
        t_eq_int((long)m.version_code, 42, "version_code");
        t_eq_int((long)m.size, 1183744, "size");
        t_eq_str(m.version, "1.4.2", "version");
        t_eq_str(m.sha256, SHA_A, "sha256");
        t_eq_str(m.url, "https://cdn.example.com/fw/album-1.4.2.bin", "url");

        /* --- 拒绝：明文 url --- */
        const char *http_json =
            "{\"version_code\":43,\"size\":100,\"sha256\":\"" SHA_A "\","
            "\"url\":\"http://cdn.example.com/fw.bin\"}";
        memset(&m, 0xAA, sizeof(m));
        t_eq_int(ota_manifest_parse(http_json, strlen(http_json), &m), APP_ERR_PARSE,
                 "http 明文拒绝");
        t_true(m.version_code == 0 && m.size == 0, "拒绝后整体清零（不留半成品）");

        /* --- 拒绝：ftp --- */
        const char *ftp_json =
            "{\"version_code\":43,\"size\":100,\"sha256\":\"" SHA_A "\","
            "\"url\":\"ftp://x/fw.bin\"}";
        t_eq_int(ota_manifest_parse(ftp_json, strlen(ftp_json), &m), APP_ERR_PARSE, "ftp 拒绝");

        /* --- 拒绝：url 里有 CRLF（请求拆分） --- */
        const char *crlf_json =
            "{\"version_code\":43,\"size\":100,\"sha256\":\"" SHA_A "\","
            "\"url\":\"https://a.b/fw\\r\\nX-Injected: 1\"}";
        t_eq_int(ota_manifest_parse(crlf_json, strlen(crlf_json), &m), APP_ERR_PARSE,
                 "url 含 CRLF 拒绝（请求拆分）");

        /* --- 拒绝：sha256 只有 63 位 / 含非 hex --- */
        const char *sha_short =
            "{\"version_code\":43,\"size\":100,\"sha256\":\"a1b2c3\","
            "\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(sha_short, strlen(sha_short), &m), APP_ERR_PARSE,
                 "sha256 位数不对拒绝");

        const char *sha_bad =
            "{\"version_code\":43,\"size\":100,\"sha256\":\"z1b2c3d4e5f60718293a4b5c6d7e8f90"
            "a1b2c3d4e5f60718293a4b5c6d7e8f90\",\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(sha_bad, strlen(sha_bad), &m), APP_ERR_PARSE,
                 "sha256 非 hex 拒绝");

        /* --- 大写 sha256 归一小写 --- */
        const char *sha_up =
            "{\"version_code\":43,\"size\":100,\"sha256\":\"" SHA_UPPER "\","
            "\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(sha_up, strlen(sha_up), &m), APP_OK, "大写 sha256 接受");
        t_eq_str(m.sha256, SHA_A, "大写归一为小写");

        /* --- 拒绝：size 0 / 超槽 / version_code 0 --- */
        const char *size0 =
            "{\"version_code\":43,\"size\":0,\"sha256\":\"" SHA_A "\","
            "\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(size0, strlen(size0), &m), APP_ERR_PARSE, "size=0 拒绝");

        const char *sizebig =
            "{\"version_code\":43,\"size\":6291456,\"sha256\":\"" SHA_A "\","
            "\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(sizebig, strlen(sizebig), &m), APP_ERR_PARSE,
                 "size 超 5MB 硬上限拒绝");

        const char *code0 =
            "{\"version_code\":0,\"size\":100,\"sha256\":\"" SHA_A "\","
            "\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(code0, strlen(code0), &m), APP_ERR_PARSE,
                 "version_code=0 拒绝（它是唯一的大小判据）");

        /* --- version 缺失：退化成 build-<code>，不阻断升级 --- */
        const char *nover =
            "{\"version_code\":77,\"size\":100,\"sha256\":\"" SHA_A "\","
            "\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(nover, strlen(nover), &m), APP_OK, "缺 version 仍通过");
        t_eq_str(m.version, "build-77", "version 退化为 build-<code>");

        /* --- 缺字段 --- */
        const char *nosha =
            "{\"version_code\":43,\"size\":100,\"url\":\"https://a.b/fw.bin\"}";
        t_eq_int(ota_manifest_parse(nosha, strlen(nosha), &m), APP_ERR_NOT_FOUND,
                 "缺 sha256 报 NOT_FOUND");

        /* --- 空体（204 已是最新） --- */
        t_eq_int(ota_manifest_parse("", 0, &m), APP_ERR_PARSE, "空体不是清单");

        /* --- 摘要比较 --- */
        t_true(ota_sha256_equal(SHA_A, SHA_A), "摘要相同");
        t_true(ota_sha256_equal(SHA_A, SHA_UPPER), "摘要大小写不敏感");
        char other[OTA_SHA256_HEX + 1];
        memcpy(other, SHA_A, sizeof(other));
        other[10] = (other[10] == 'a') ? 'b' : 'a';
        t_true(!ota_sha256_equal(SHA_A, other), "摘要不同");
        char shortsha[OTA_SHA256_HEX + 1];
        memcpy(shortsha, SHA_A, sizeof(shortsha));
        shortsha[63] = '\0';
        t_true(!ota_sha256_equal(SHA_A, shortsha), "63 位摘要不算相等");
        t_true(!ota_sha256_equal(SHA_A, NULL), "NULL 不崩");
    }

    /* ============================================================ 2. 版本码换算 */
    t_begin("ota_version_code");
    {
        t_eq_int((long)ota_version_code_from_str("1.4.2"), 10402, "1.4.2 → 10402");
        t_eq_int((long)ota_version_code_from_str("0.0.1"), 1, "0.0.1 → 1");
        t_eq_int((long)ota_version_code_from_str("1.4"), 10400, "只有两段 → patch 记 0");
        t_eq_int((long)ota_version_code_from_str("v2.10.3"), 21003, "允许 v 前缀");
        t_eq_int((long)ota_version_code_from_str("1.4.2-rc1"), 10402, "后缀不影响主版本");
        t_eq_int((long)ota_version_code_from_str("dev"), 0, "纯文字 → 0（升级关闭）");
        t_eq_int((long)ota_version_code_from_str(""), 0, "空串 → 0");
        t_eq_int((long)ota_version_code_from_str(NULL), 0, "NULL 不崩");
        t_eq_int((long)ota_version_code_from_str("1.400.2"), 0, "段超两位 → 0（不认识）");
    }

    /* ============================================================ 3. 退避曲线 */
    t_begin("ota_backoff");
    {
        t_eq_int((long)ota_backoff_ms(0), 30000, "第 1 次失败 30s");
        t_eq_int((long)ota_backoff_ms(1), 60000, "第 2 次 60s");
        t_eq_int((long)ota_backoff_ms(2), 120000, "第 3 次 120s");
        t_eq_int((long)ota_backoff_ms(3), 240000, "第 4 次 240s");
        t_eq_int((long)ota_backoff_ms(4), 480000, "第 5 次 480s");
        t_eq_int((long)ota_backoff_ms(9), (long)OTA_BACKOFF_MAX_MS, "封顶 30min");
        t_eq_int((long)ota_backoff_ms(200), (long)OTA_BACKOFF_MAX_MS, "attempt 溢出也不越界");
    }

    /* ============================================================ 4. 进度单调 */
    t_begin("ota_progress");
    {
        t_eq_int(ota_progress_pct(0, 1000, 0), 0, "0%");
        t_eq_int(ota_progress_pct(500, 1000, 0), 50, "50%");
        t_eq_int(ota_progress_pct(1000, 1000, 0), 100, "100%");
        t_eq_int(ota_progress_pct(30, 1000, 80), 80, "done 变小 → 保持 80（不倒退）");
        t_eq_int(ota_progress_pct(0, 0, 42), 42, "total=0 不炸，保持原值");
        t_eq_int(ota_progress_pct(999999, 1000, 0), 100, "超出也不越界 100");
    }

    /* ============================================================ 5. 判定顺序 */
    t_begin("ota_gate");
    {
        ota_gate_in_t g;
        memset(&g, 0, sizeof(g));
        g.cur_version_code = 10;
        g.manifest_version_code = 11;
        g.manifest_size = 1000;
        g.slot_bytes = 5U * 1024U * 1024U;
        g.net_up = true;
        g.since_fail_ms = UINT32_MAX;

        t_eq_int(ota_gate(&g), OTA_GO, "正常条件 → GO");

        g.manifest_version_code = 10;
        t_eq_int(ota_gate(&g), OTA_SKIP_NOT_NEWER, "同版本拒绝（防重放旧清单）");
        g.manifest_version_code = 9;
        t_eq_int(ota_gate(&g), OTA_SKIP_NOT_NEWER, "低版本拒绝（防降级）");

        g.manifest_version_code = 11;
        g.manifest_size = 6U * 1024U * 1024U;
        t_eq_int(ota_gate(&g), OTA_SKIP_TOO_LARGE, "超槽拒绝");
        g.manifest_size = 1000;

        g.net_up = false;
        t_eq_int(ota_gate(&g), OTA_DEFER_OFFLINE, "断网 → 推迟");
        g.net_up = true;

        g.busy = true;
        t_eq_int(ota_gate(&g), OTA_DEFER_BUSY, "用户在交互 → 让路");
        g.busy = false;

        g.attempt = 1;
        g.since_fail_ms = 1000;
        t_eq_int(ota_gate(&g), OTA_DEFER_BACKOFF, "退避未到 → 推迟");
        g.since_fail_ms = 30000;
        t_eq_int(ota_gate(&g), OTA_GO, "退避到期 → GO");

        g.attempt = OTA_MAX_ATTEMPTS;
        g.since_fail_ms = 100000000;
        t_eq_int(ota_gate(&g), OTA_GIVE_UP, "失败次数用完 → 放弃");

        /* 判定顺序：版本不更新 + 超槽，必须先报版本，因为那是更根本的原因 */
        g.attempt = 0;
        g.manifest_version_code = 5;
        g.manifest_size = 6U * 1024U * 1024U;
        t_eq_int(ota_gate(&g), OTA_SKIP_NOT_NEWER, "顺序：版本先于容量");

        /* slot_bytes=0（未知）时按硬上限判 */
        g.manifest_version_code = 11;
        g.manifest_size = 5U * 1024U * 1024U;
        g.slot_bytes = 0;
        t_eq_int(ota_gate(&g), OTA_GO, "槽容量未知时按 5MB 硬上限，恰好等于也算够");
    }

    /* ============================================================ 6. 开机确认 */
    t_begin("ota_boot_verdict");
    {
        t_eq_int(ota_boot_verdict(false, OTA_SELFTEST_OK, true, 999999),
                 OTA_BOOT_NONE, "不是待确认镜像 → 什么都不做");
        t_eq_int(ota_boot_verdict(true, OTA_SELFTEST_OK, true, 100),
                 OTA_BOOT_MARK_VALID, "自检过 + 联过网 → 确认");
        t_eq_int(ota_boot_verdict(true, OTA_SELFTEST_OK, false, 1000),
                 OTA_BOOT_WAIT, "没联过网 → 先等");
        t_eq_int(ota_boot_verdict(true, OTA_SELFTEST_OK, false, OTA_BOOT_OFFLINE_MAX_MS),
                 OTA_BOOT_MARK_VALID, "等 10min 仍没网 → 兜底确认（否则永远回滚）");
        t_eq_int(ota_boot_verdict(true, OTA_SELFTEST_FAIL, true, 1000),
                 OTA_BOOT_WAIT, "自检失败但还在宽限期内 → 先让屏把话说完");
        t_eq_int(ota_boot_verdict(true, OTA_SELFTEST_FAIL, true, OTA_BOOT_GRACE_MS),
                 OTA_BOOT_ROLLBACK, "宽限期到 → 主动回滚");
        t_eq_int(ota_boot_verdict(true, OTA_SELFTEST_PENDING, true, OTA_BOOT_SELFTEST_MAX_MS),
                 OTA_BOOT_ROLLBACK, "自检卡死超时也回滚（不能永远挂着）");
        /* 自检失败优先于"联过网"：Wi-Fi 好但屏不亮，同样必须回滚 */
        t_eq_int(ota_boot_verdict(true, OTA_SELFTEST_FAIL, true, 999999),
                 OTA_BOOT_ROLLBACK, "联过网也救不了自检失败");
    }

    /* ============================================================ 7. 正常一轮 */
    t_begin("sm_happy");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, false);
        sm.cur_version_code = 10;

        const ota_action_t last = run(&sm, &p, 1000, 64);
        t_eq_int(last, OTA_ACT_READY, "跑到 READY");
        t_eq_int(f.begins, 1, "begin 一次");
        t_eq_int(f.writes, 3, "3000 字节 / 1000 一片 = 3 次写入");
        t_eq_int(f.digests, 1, "摘要算一次");
        t_eq_int(f.finishes, 1, "finish 一次");
        t_eq_int(f.emitted_avail, 1, "播报一次「有更新」");
        t_eq_int(f.emitted_ready, 1, "播报一次「就绪」");
        t_eq_int(f.emitted_fail, 0, "没有失败播报");
        t_eq_int((long)sm.stat_bytes, 3000, "字节数与清单一致");
        t_eq_int(sm.state, OTA_SM_READY, "终态 READY");
        t_eq_int(f.last_pct, 100, "进度到 100");
    }

    /* ============================================================ 8. 服务端忽略 Range */
    t_begin("sm_range_ignored");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, false);
        sm.cur_version_code = 10;

        /* 先正常写掉两片，再让第三片回 RANGE */
        step(&sm, &p, 1000); /* MANIFEST */
        step(&sm, &p, 1000); /* BEGIN */
        step(&sm, &p, 1000); /* CHUNK 0 */
        step(&sm, &p, 1000); /* WRITE 1000 */
        step(&sm, &p, 1000); /* CHUNK 1000 */
        step(&sm, &p, 1000); /* WRITE 2000 */
        t_eq_int((long)sm.written, 2000, "已写 2000");
        const uint32_t pct_before = sm.pct;
        t_eq_int((long)pct_before, 66, "此刻 66%");

        f.chunk_res = OTA_RES_RANGE;
        step(&sm, &p, 1000); /* CHUNK → RANGE */
        t_eq_int(sm.state, OTA_SM_ABORT, "回 Range → 先 abort");
        t_eq_int((long)sm.written, 0, "已写字节作废");
        t_eq_int((long)sm.pct, 66, "进度高水位保留（不许倒退到 0）");
        step(&sm, &p, 1000); /* ABORT → BEGIN */
        t_eq_int(sm.state, OTA_SM_BEGIN, "abort 后重新 begin，不追加");

        f.chunk_res = OTA_RES_OK;
        const ota_action_t last = run(&sm, &p, 1000, 64);
        t_eq_int(last, OTA_ACT_READY, "重来一遍能成功");
        t_eq_int(f.begins, 2, "begin 两次（第一次作废）");
        t_eq_int(f.aborts, 1, "abort 一次");
    }

    /* ============================================================ 9. 摘要不符 */
    t_begin("sm_digest_bad");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        /* 端口算出来的是另一份摘要 —— 模拟传输中被改坏的字节 */
        memcpy(f.digest_out, "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
               OTA_SHA256_HEX + 1);
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, false);
        sm.cur_version_code = 10;

        run(&sm, &p, 1000, 64);
        t_eq_int(f.finishes, 0, "摘要不符 → 绝不调finish（分区不能被标成可启动）");
        t_eq_int(f.aborts, 1, "摘要不符 → 必须 abort");
        t_eq_int(sm.state, OTA_SM_IDLE, "回到 IDLE 等退避");
        t_eq_int((long)f.last_fail_sig, OTA_FAIL_DIGEST, "失败原因是 DIGEST");
    }

    /* ============================================================ 10. 单片重试用尽 */
    t_begin("sm_chunk_retry");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, false);
        sm.cur_version_code = 10;

        step(&sm, &p, 1000); /* MANIFEST */
        step(&sm, &p, 1000); /* BEGIN */
        f.chunk_res = OTA_RES_RETRY;
        step(&sm, &p, 1000); /* CHUNK 失败 1，不 abort（还没写过） */
        t_eq_int(sm.state, OTA_SM_CHUNK, "第一次失败留在 CHUNK 重试");
        t_eq_int(f.aborts, 0, "第一次失败不 abort");
        step(&sm, &p, 3000); /* 2s 后才允许重试，此刻应 WAIT */
        /* 上面这步因为没到 2s 会返回 WAIT，状态不变 */
        t_eq_int(sm.state, OTA_SM_CHUNK, "退避期内状态不变");
        step(&sm, &p, 5000); /* CHUNK 失败 2 */
        step(&sm, &p, 8000); /* CHUNK 失败 3 → 放弃这一轮 */
        t_eq_int(f.aborts, 1, "重试用尽 → abort");
        t_eq_int(sm.state, OTA_SM_IDLE, "回到 IDLE");
        t_eq_int((long)f.last_fail_sig, OTA_FAIL_NET, "失败原因是 NET");
        t_eq_int(f.writes, 0, "一个字节都没写进槽");
    }

    /* ============================================================ 11. 服务端多给字节 */
    t_begin("sm_overrun");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, false);
        sm.cur_version_code = 10;

        step(&sm, &p, 1000); /* MANIFEST */
        step(&sm, &p, 1000); /* BEGIN */
        /* 端口违背契约，一次给了 4000 字节（清单只声明 3000） */
        sm.chunk.buf = s_data;
        sm.chunk.len = 4000;
        sm.state = OTA_SM_CHUNK;
        ota_sm_result(&sm, 1000, OTA_RES_OK);
        t_eq_int((long)f.last_fail_sig, OTA_FAIL_OVERRUN, "超出清单声明 → OVERRUN");
        step(&sm, &p, 1000); /* 执行 ABORT */
        t_eq_int(f.aborts, 1, "必须 abort，不能把槽写过界");
        t_eq_int(f.writes, 0, "那片根本没写");
    }

    /* ============================================================ 12. 不更新就不动槽 */
    t_begin("sm_not_newer");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, false);
        sm.cur_version_code = 42; /* 和清单同版本 */

        const ota_action_t act = step(&sm, &p, 1000);
        t_eq_int(act, OTA_ACT_MANIFEST, "只取清单");
        t_eq_int(f.begins, 0, "不 begin（同版本不许重刷）");
        t_eq_int(sm.state, OTA_SM_IDLE, "直接回 IDLE");
        t_eq_int(f.emitted_avail, 0, "不播报「有更新」");
        t_eq_int(f.emitted_fail, 0, "也不播报失败（这是常态，不是错误）");
        t_true(sm.next_check_ms == 1000U + OTA_CHECK_INTERVAL_MS, "推到明天再查");
    }

    /* ============================================================ 13. 204 已是最新 */
    t_begin("sm_none");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        f.manifest_res = OTA_RES_NONE; /* 服务端 204 */
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, false);
        sm.cur_version_code = 10;

        step(&sm, &p, 1000);
        t_eq_int(sm.state, OTA_SM_IDLE, "204 直接回 IDLE");
        t_eq_int(f.emitted_fail, 0, "204 不算失败（大多数日子都走这条路，不能刷错误）");
        t_eq_int(f.emitted_avail, 0, "也不播报「有更新」");
        t_true(sm.next_check_ms == 1000U + OTA_CHECK_INTERVAL_MS, "推到明天");
    }

    /* ============================================================ 14. 断网不查 */
    t_begin("sm_offline");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, false, false);
        sm.cur_version_code = 10;

        step(&sm, &p, 1000); /* 拉清单（清单是缓存的/或已拿到） */
        t_eq_int(f.begins, 0, "断网不开始下载");
        t_eq_int(sm.state, OTA_SM_IDLE, "回 IDLE");
        t_true(sm.next_check_ms == 1000U + OTA_BACKOFF_MIN_MS, "30s 后再看（等联网事件催）");

        /* 联网事件催一下，立刻重查 */
        ota_sm_set_env(&sm, true, false);
        ota_sm_kick(&sm, 2000);
        step(&sm, &p, 2000); /* MANIFEST */
        step(&sm, &p, 2000); /* BEGIN */
        t_eq_int(f.begins, 1, "催过之后开始下载");
    }

    /* ============================================================ 15. 用户交互时让路 */
    t_begin("sm_busy");
    {
        fake_reset(&f, k_sm_json);
        f.data = s_data;
        f.data_len = 3000;
        p = fake_ports(&f);
        ota_sm_init(&sm, &p);
        ota_sm_set_env(&sm, true, true); /* 正在语音交互 */
        sm.cur_version_code = 10;

        step(&sm, &p, 1000);
        t_eq_int(f.begins, 0, "交互中不抢 flash 带宽（擦除会停 50ms）");
        t_true(sm.next_check_ms == 1000U + OTA_DEFER_RETRY_MS, "5 分钟后再看");
    }

    return t_summary();
}
