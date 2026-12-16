/**
 * t_cmd_exec.c — 命令执行机单测（开发文档 §8.1 / 技术方案 §4.8）
 *
 * 用假时钟 + 假端口把「只有在现场偶遇」的分支变成必现用例：
 *   下载到一半断网、对象被删、ack 丢失、下到的字节坏了、卡住不动二十秒。
 *
 * 断言的是**动作序列**而不是内部字段：只要状态机的对外行为对了，内部怎么改都行。
 */
#include <stdio.h>
#include <string.h>

#include "t.h"

#include "cmd_exec.h"
#include "cmd_gate.h"

/* ------------------------------------------------------------------ 假端口 */

#define FAKE_SEQ_MAX 4
#define FAKE_LOG_MAX 64
#define FAKE_SIG_MAX 32

typedef struct {
    ce_result_t r;
    const char *id;
    uint64_t    gen;
    const char *type;
    const char *asset;
    uint16_t    count;
} poll_spec_t;

typedef struct {
    /* poll 脚本：用完后一律回 EMPTY（模拟队列清空） */
    poll_spec_t poll[FAKE_SEQ_MAX];
    int         poll_n;
    int         poll_i;

    ce_result_t ticket[FAKE_SEQ_MAX];
    int         ticket_n;
    int         ticket_i;

    ce_result_t download[FAKE_SEQ_MAX];
    int         download_n;
    int         download_i;

    ce_result_t commit[FAKE_SEQ_MAX];
    int         commit_n;
    int         commit_i;

    ce_result_t show[FAKE_SEQ_MAX];
    int         show_n;
    int         show_i;

    ce_result_t ack[FAKE_SEQ_MAX];
    int         ack_n;
    int         ack_i;

    ce_result_t reserve[FAKE_SEQ_MAX];
    int         reserve_n;
    int         reserve_i;

    ce_result_t purge[FAKE_SEQ_MAX];
    int         purge_n;
    int         purge_i;

    bool cached;
    bool render_failure;
    ce_ack_result_t last_ack_result;

    /* 调用记录 */
    ce_action_t log[FAKE_LOG_MAX];
    int         log_n;
    ce_signal_t sig[FAKE_SIG_MAX];
    int         sig_n;
    char        acked_id[FAKE_SEQ_MAX][CE_CMD_ID_MAX];
    uint32_t    acked_gen[FAKE_SEQ_MAX];
    int         acked_n;
    int         ack_calls; /* ack 端口被调用次数（含失败） */
    char        shown_id[CE_ASSET_ID_MAX];
} fake_t;

static ce_result_t pick(ce_result_t *arr, int n, int *idx)
{
    if (n <= 0) {
        return CE_OK;
    }
    const int i = (*idx < n) ? *idx : (n - 1);
    (*idx)++;
    return arr[i];
}

static void record(fake_t *f, ce_action_t act)
{
    if (f->log_n < FAKE_LOG_MAX) {
        f->log[f->log_n++] = act;
    }
}

static ce_result_t p_poll(void *user, cmd_exec_job_t *out)
{
    fake_t *f = user;
    memset(out, 0, sizeof(*out));

    if (f->poll_i >= f->poll_n) {
        record(f, CE_ACT_POLL);
        /* 失败类脚本视为「网络一直不通」：重复同一个结果，方便测退避曲线。
         * 成功类脚本用完即 EMPTY，模拟队列被排空。 */
        if (f->poll_n > 0 && f->poll[f->poll_n - 1].r != CE_OK) {
            return f->poll[f->poll_n - 1].r;
        }
        f->poll_i++;
        return CE_EMPTY;
    }

    const poll_spec_t *s = &f->poll[f->poll_i++];
    record(f, CE_ACT_POLL);
    if (s->r != CE_OK) {
        return s->r;
    }
    snprintf(out->command_id, sizeof(out->command_id), "%s", s->id);
    snprintf(out->type, sizeof(out->type), "%s", s->type);
    if (s->asset != NULL) {
        snprintf(out->asset_id, sizeof(out->asset_id), "%s", s->asset);
    }
    out->generation = s->gen;
    out->count = s->count;
    return CE_OK;
}

static ce_result_t p_ticket(void *user, const char *asset_id, const char *layer,
                            char *url, size_t cap, uint32_t *ttl_s)
{
    fake_t *f = user;
    record(f, CE_ACT_TICKET);
    (void)asset_id;
    (void)layer;
    snprintf(url, cap, "http://fake/%s/L1.jpg", asset_id);
    *ttl_s = 900;
    return pick(f->ticket, f->ticket_n, &f->ticket_i);
}

static ce_result_t p_download(void *user, const char *asset_id, const char *url, uint32_t *bytes)
{
    fake_t *f = user;
    record(f, CE_ACT_DOWNLOAD);
    (void)asset_id;
    /* 发现没拿到凭证 URL 是典型接线错误，专门断言一次 */
    if (url == NULL || url[0] == '\0') {
        return CE_FATAL;
    }
    *bytes = 231112;
    return pick(f->download, f->download_n, &f->download_i);
}

static ce_result_t p_commit(void *user, const char *asset_id, uint32_t bytes)
{
    fake_t *f = user;
    record(f, CE_ACT_COMMIT);
    (void)asset_id;
    if (bytes == 0) {
        return CE_FATAL;
    }
    return pick(f->commit, f->commit_n, &f->commit_i);
}

static ce_result_t p_show(void *user, const char *asset_id, uint32_t *revision)
{
    fake_t *f = user;
    record(f, CE_ACT_SHOW);
    snprintf(f->shown_id, sizeof(f->shown_id), "%s", asset_id);
    if (revision != NULL) {
        *revision = 7U;
    }
    return pick(f->show, f->show_n, &f->show_i);
}

static ce_result_t p_ack(void *user, const char *command_id, uint64_t generation,
                         ce_ack_result_t result)
{
    fake_t *f = user;
    record(f, CE_ACT_ACK);
    (void)command_id;
    (void)generation;
    f->last_ack_result = result;
    f->ack_calls++;
    return pick(f->ack, f->ack_n, &f->ack_i);
}

static bool p_cached(void *user, const char *asset_id)
{
    fake_t *f = user;
    (void)asset_id;
    return f->cached;
}

static ce_result_t p_reserve(void *user, uint32_t need_bytes)
{
    fake_t *f = user;
    record(f, CE_ACT_RESERVE);
    (void)need_bytes;
    return pick(f->reserve, f->reserve_n, &f->reserve_i);
}

static ce_result_t p_purge(void *user)
{
    fake_t *f = user;
    record(f, CE_ACT_PURGE);
    return pick(f->purge, f->purge_n, &f->purge_i);
}

static void p_emit(void *user, ce_signal_t sig)
{
    fake_t *f = user;
    if (f->sig_n < FAKE_SIG_MAX) {
        f->sig[f->sig_n++] = sig;
    }
}

static void fake_reset(fake_t *f)
{
    memset(f, 0, sizeof(*f));
}

static cmd_exec_ports_t make_ports(fake_t *f)
{
    cmd_exec_ports_t p = {
        .user = f,
        .poll = p_poll,
        .ticket = p_ticket,
        .download = p_download,
        .commit = p_commit,
        .show = p_show,
        .ack = p_ack,
        .cached = p_cached,
        .reserve = p_reserve,
        .purge = p_purge,
        .emit = p_emit,
    };
    return p;
}

/* ------------------------------------------------------------------ 驱动器 */

/* 执行一步（取动作 → 调端口 → 回灌），返回执行的动作 */
static ce_action_t step(fake_t *f, cmd_exec_t *ce, uint32_t now_ms)
{
    uint32_t sleep_ms = 0;
    const ce_action_t act = cmd_exec_next(ce, now_ms, &sleep_ms);
    cmd_exec_job_t *job = (cmd_exec_job_t *)cmd_exec_job(ce);
    if (act == CE_ACT_WAIT) {
        return act;
    }
    if (act == CE_ACT_WAIT_RENDER) {
        cmd_exec_render_result(ce, now_ms, job->render_revision, !f->render_failure);
        return act;
    }

    ce_result_t r = CE_OK;

    switch (act) {
    case CE_ACT_POLL:     r = p_poll(f, job); break;
    case CE_ACT_RESERVE:  r = p_reserve(f, CE_RESERVE_BYTES); break;
    case CE_ACT_TICKET:
        r = p_ticket(f, job->asset_id, CE_LAYER_L1, job->url, sizeof(job->url), &job->ttl_s);
        break;
    case CE_ACT_DOWNLOAD: r = p_download(f, job->asset_id, job->url, &job->bytes); break;
    case CE_ACT_COMMIT:   r = p_commit(f, job->asset_id, job->bytes); break;
    case CE_ACT_PURGE:    r = p_purge(f); break;
    case CE_ACT_SHOW:     r = p_show(f, job->asset_id, &job->render_revision); break;
    case CE_ACT_ACK:
        r = p_ack(f, job->command_id, job->generation, ce->ack_result);
        if (r == CE_OK && f->acked_n < FAKE_SEQ_MAX) {
            snprintf(f->acked_id[f->acked_n], CE_CMD_ID_MAX, "%s", job->command_id);
            f->acked_gen[f->acked_n] = job->generation;
            f->acked_n++;
        }
        break;
    case CE_ACT_WAIT:
    case CE_ACT_WAIT_RENDER:
    default:
        return act;
    }

    cmd_exec_result(ce, now_ms, r);
    return act;
}

/* 一直跑到 WAIT（或跑满上限防止死循环）。
 * 时钟不自动前进：所有超时都是显式构造的，避免「测试自己把 deadline 走完」这种假通过。 */
static int run_to_wait(fake_t *f, cmd_exec_t *ce, uint32_t *now_ms)
{
    int n = 0;
    while (n < 32) {
        const ce_action_t act = step(f, ce, *now_ms);
        if (act == CE_ACT_WAIT) {
            break;
        }
        n++;
    }
    return n;
}

static bool log_equals(const fake_t *f, const ce_action_t *want, int n)
{
    if (f->log_n != n) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (f->log[i] != want[i]) {
            return false;
        }
    }
    return true;
}

static int count_action(const fake_t *f, ce_action_t act)
{
    int n = 0;
    for (int i = 0; i < f->log_n; i++) {
        if (f->log[i] == act) {
            n++;
        }
    }
    return n;
}

static int count_signal(const fake_t *f, ce_signal_t sig)
{
    int n = 0;
    for (int i = 0; i < f->sig_n; i++) {
        if (f->sig[i] == sig) {
            n++;
        }
    }
    return n;
}

/* 装一条标准 show_assets 命令 */
static void script_one(fake_t *f, const char *id, uint64_t gen, const char *asset)
{
    f->poll[0].r = CE_OK;
    f->poll[0].id = id;
    f->poll[0].gen = gen;
    f->poll[0].type = CE_TYPE_SHOW_ASSETS;
    f->poll[0].asset = asset;
    f->poll[0].count = 1;
    f->poll_n = 1;
    f->poll_i = 0;
}

#define ASSET_A "bffed385-8787-41f1-be23-b75a5bd0cfb4"

/* ------------------------------------------------------------------ 用例 */

int main(void)
{
    t_begin("cmd_exec");

    /* 1. 上电即拉 + 空队列回到心跳节律 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        uint32_t now = 0;
        uint32_t sleep_ms = 0;
        t_eq_int(cmd_exec_next(&ce, now, &sleep_ms), CE_ACT_POLL, "1.1 初始化后立刻拉取，不等一个心跳周期");
        run_to_wait(&f, &ce, &now);

        t_eq_int(cmd_exec_next(&ce, 0, &sleep_ms), CE_ACT_WAIT, "1.2 空队列返回 WAIT");
        t_eq_int(sleep_ms, (long)CE_POLL_INTERVAL_MS, "1.3 下一次轮询按 CE_POLL_INTERVAL_MS 排");
        t_eq_int(cmd_exec_next(&ce, CE_POLL_INTERVAL_MS - 1, &sleep_ms), CE_ACT_WAIT, "1.4 未到点不拉");
        t_eq_int(sleep_ms, 1, "1.5 剩余 1ms");
        t_eq_int(cmd_exec_next(&ce, CE_POLL_INTERVAL_MS, &sleep_ms), CE_ACT_POLL, "1.6 到点即拉");
        t_eq_int((long)ce.stat_polls, 1, "1.7 空队列只拉了一次");
    }

    /* 2. 完整链路：六步顺序 + 信号 + 立刻排空队列 */
    {
        /* 最后那个 POLL 是「ack 成功后立即再拉一次」——一次 poll 只执行一条命令，
         * 队列里是否还有命令只能再问一次服务端 */
        static const ce_action_t want[] = {
            CE_ACT_POLL, CE_ACT_RESERVE, CE_ACT_TICKET, CE_ACT_DOWNLOAD,
            CE_ACT_COMMIT, CE_ACT_SHOW, CE_ACT_ACK, CE_ACT_POLL,
        };
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0001", 7, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_true(log_equals(&f, want, 8), "2.1 顺序为 poll→reserve→ticket→download→commit→show→ack");
        t_eq_int(f.acked_n, 1, "2.2 ack 恰好一次");
        t_eq_str(f.acked_id[0], "cmd-0001", "2.3 ack 带的是命令 id");
        t_eq_int((long)f.acked_gen[0], 7, "2.4 ack 带 generation");
        t_eq_int(f.last_ack_result, CE_ACK_DISPLAYED, "2.4b ack 明确标记实际显示成功");
        t_eq_str(f.shown_id, ASSET_A, "2.5 展示的是命令里的 asset");
        t_eq_int(count_signal(&f, CE_SIG_CMD_ACCEPTED), 1, "2.6 播报准入");
        /* 真机「点一下没反应最长 12s」的修复点：要下载就必须先播报加载态 */
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_LOADING), 1, "2.6b 需要下载时播报加载态");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_READY), 1, "2.7 播报照片就绪");
        t_eq_int(count_signal(&f, CE_SIG_CMD_ACKED), 1, "2.8 播报已闭环");
        t_eq_int((long)ce.stat_acked, 1, "2.9 统计 ack 一条");
        t_eq_int((long)ce.stat_polls, 2, "2.10 排空队列只多一次 poll");
        t_eq_int((long)ce.poll_due_ms, (long)(now + CE_POLL_INTERVAL_MS),
                 "2.11 队列空了才回到空闲心跳");
    }

    /* 2b. 首帧显示失败不立刻定论：先重试，到 deadline 仍失败才 failed */
    {
        fake_t f;
        fake_reset(&f);
        f.cached = true;
        f.render_failure = true;
        cmd_gate_reset();
        script_one(&f, "cmd-render-fail", 71, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);
        t_eq_int(ce.state, CE_RENDER, "2b.1 首帧失败仍留在 RENDER 等待重试");
        t_eq_int(f.last_ack_result, CE_ACK_IGNORED, "2b.2 首帧失败不立刻 ack");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_READY), 0, "2b.3 失败不播报照片就绪");

        step(&f, &ce, CE_JOB_DEADLINE_MS);
        t_eq_int(f.last_ack_result, CE_ACK_FAILED, "2b.4 到 deadline 仍失败才 ack failed");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_FAIL), 1, "2b.5 超时失败播报照片错误");
    }

    /* 2b2. 首帧失败后下一帧成功：必须报 displayed，不能再报 failed（现场误报回归） */
    {
        fake_t f;
        fake_reset(&f);
        f.cached = true;
        cmd_gate_reset();
        script_one(&f, "cmd-render-flaky", 711, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        step(&f, &ce, 0U); /* poll */
        step(&f, &ce, 0U); /* show -> RENDER */
        const uint32_t revision = ce.job.render_revision;
        cmd_exec_render_result(&ce, 1U, revision, false); /* 首帧瞬时失败 */
        t_eq_int(ce.state, CE_RENDER, "2b2.1 瞬时失败不结束命令");
        t_eq_int(f.last_ack_result, CE_ACK_IGNORED, "2b2.2 瞬时失败不 ack");
        cmd_exec_render_result(&ce, 2U, revision, true);  /* 下一帧成功 */
        t_eq_int(ce.state, CE_ACK, "2b2.3 重试成功进入 ACK");
        step(&f, &ce, 2U);
        t_eq_int(f.last_ack_result, CE_ACK_DISPLAYED, "2b2.4 重试成功 ack displayed");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_READY), 1, "2b2.5 重试成功播报就绪");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_FAIL), 0, "2b2.6 不再误报失败");
    }

    /* 2c. 只接受与当前 show 对应的渲染 revision */
    {
        fake_t f;
        fake_reset(&f);
        f.cached = true;
        cmd_gate_reset();
        script_one(&f, "cmd-render-revision", 72, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        step(&f, &ce, 0U); /* poll */
        step(&f, &ce, 0U); /* show */
        t_eq_int(ce.state, CE_RENDER, "2c.1 show 后等待异步渲染");
        cmd_exec_render_result(&ce, 1U, ce.job.render_revision + 1U, true);
        t_eq_int(ce.state, CE_RENDER, "2c.2 旧 revision 回执不完成当前命令");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_READY), 0, "2c.3 revision 不匹配不播报就绪");
        cmd_exec_render_result(&ce, 2U, ce.job.render_revision, true);
        t_eq_int(ce.state, CE_ACK, "2c.4 正确 revision 完成渲染");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_READY), 1, "2c.5 正确 revision 才播报就绪");
        step(&f, &ce, 2U);
        t_eq_int(f.last_ack_result, CE_ACK_DISPLAYED, "2c.6 正确 revision 使用 displayed ack");
    }

    /* 2d. 渲染回执超时必须收敛到 failed，而不是悬挂或误报成功 */
    {
        fake_t f;
        fake_reset(&f);
        f.cached = true;
        cmd_gate_reset();
        script_one(&f, "cmd-render-timeout", 73, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        step(&f, &ce, 0U); /* poll */
        step(&f, &ce, 0U); /* show */
        uint32_t sleep_ms = 0U;
        t_eq_int(cmd_exec_next(&ce, CE_JOB_DEADLINE_MS - 1U, &sleep_ms),
                 CE_ACT_WAIT_RENDER, "2d.1 deadline 前仍等待渲染");
        t_eq_int(cmd_exec_next(&ce, CE_JOB_DEADLINE_MS, &sleep_ms),
                 CE_ACT_ACK, "2d.2 deadline 到达转入 ack");
        step(&f, &ce, CE_JOB_DEADLINE_MS);
        t_eq_int(f.last_ack_result, CE_ACK_FAILED, "2d.3 渲染超时标记 failed");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_READY), 0, "2d.4 渲染超时不播报就绪");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_FAIL), 1, "2d.5 渲染超时播报照片错误");
    }

    /* 3. 命中缓存：跳过换凭证/下载/校验 */
    {
        static const ce_action_t want[] = { CE_ACT_POLL, CE_ACT_SHOW, CE_ACT_ACK, CE_ACT_POLL };
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0002", 8, ASSET_A);
        f.cached = true;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);
        t_true(log_equals(&f, want, 4), "3.1 缓存命中只剩 poll→show→ack");
        t_eq_int(f.acked_n, 1, "3.2 命中缓存也要 ack");
        /* 命中缓存时下载/校验整段被跳过，此时播报加载态等于让屏白闪一下占位 */
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_LOADING), 0, "3.3 命中缓存不闪占位");
    }

    /* 4. DUP：重投同一条，只补 ack 不重下 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0003", 9, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        /* 云端没收到 ack，同一条又回来 */
        f.poll_n = 1;
        f.poll_i = 0;
        f.log_n = 0;
        ce.poll_due_ms = now;
        run_to_wait(&f, &ce, &now);

        static const ce_action_t want[] = { CE_ACT_POLL, CE_ACT_ACK, CE_ACT_POLL };
        t_true(log_equals(&f, want, 3), "4.1 重投只走 poll→ack，不重复下载");
        t_eq_int(f.acked_n, 2, "4.2 补了第二次 ack（止住重投）");
        t_eq_int(count_signal(&f, CE_SIG_CMD_ACCEPTED), 1, "4.3 DUP 不再播报准入");
    }

    /* 5. STALE：generation 回退的命令 ack 掉但不执行 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-new", 12, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        /* 乱序到达了一条更老的命令 */
        fake_reset(&f);
        script_one(&f, "cmd-old", 5, ASSET_A);
        ports = make_ports(&f);
        cmd_exec_init(&ce, &ports); /* 保留 gate 状态，只重置执行机 */
        ce.poll_due_ms = now;
        run_to_wait(&f, &ce, &now);

        static const ce_action_t want[] = { CE_ACT_POLL, CE_ACT_ACK, CE_ACT_POLL };
        t_true(log_equals(&f, want, 3), "5.1 generation 回退只 ack 不执行");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_READY), 0, "5.2 不播报照片就绪");
    }

    /* 6. 断网：不 ack，命令下一轮原样回来（核心：forget 防止被 DUP 吞掉） */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0004", 20, ASSET_A);
        f.download[0] = CE_OFFLINE;
        f.download_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(f.acked_n, 0, "6.1 断网绝不 ack（否则命令永久丢失）");
        t_eq_int((long)ce.poll_due_ms, (long)(now + CE_POLL_BACKOFF_MIN_MS), "6.2 退避 3s");
        t_true(!cmd_gate_seen("cmd-0004"), "6.3 放弃执行后已移出准入窗口");

        /* 网络恢复，服务端仍返回同一条 */
        fake_reset(&f);
        script_one(&f, "cmd-0004", 20, ASSET_A);
        ports = make_ports(&f);
        cmd_exec_init(&ce, &ports);
        ce.poll_due_ms = now + CE_POLL_BACKOFF_MIN_MS;
        now += CE_POLL_BACKOFF_MIN_MS;
        run_to_wait(&f, &ce, &now);

        t_eq_int(count_signal(&f, CE_SIG_CMD_ACCEPTED), 1, "6.4 命令重新被接受（没被 DUP 吞掉）");
        t_eq_int(f.acked_n, 1, "6.5 恢复后正常执行并 ack");
    }

    /* 7. 单步重试一次：第二次成功 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0005", 21, ASSET_A);
        f.ticket[0] = CE_RETRY;
        f.ticket[1] = CE_OK;
        f.ticket_n = 2;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(count_action(&f, CE_ACT_TICKET), 2, "7.1 凭证换失败原地重试一次");
        t_eq_int(f.acked_n, 1, "7.2 重试成功后照常 ack");
    }

    /* 8. 重试两次仍失败：放弃且不 ack */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0006", 22, ASSET_A);
        f.ticket[0] = CE_RETRY;
        f.ticket[1] = CE_RETRY;
        f.ticket_n = 2;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(count_action(&f, CE_ACT_TICKET), 2, "8.1 最多尝试两次");
        t_eq_int(f.acked_n, 0, "8.2 未执行成功不 ack");
        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 0, "8.3 不会越过凭证直接下载");
    }

    /* 9. 致命失败（照片已删）必须 ack，否则永久堵住队头 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0007", 23, ASSET_A);
        f.ticket[0] = CE_FATAL;
        f.ticket_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(f.acked_n, 1, "9.1 404 类失败必须 ack");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_FAIL), 1, "9.2 播报「这张照片显示不了」");
        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 0, "9.3 不下载");
    }

    /* 10. 校验不过：重下一轮后成功 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0008", 24, ASSET_A);
        f.commit[0] = CE_RETRY; /* 长度不符 */
        f.commit[1] = CE_OK;
        f.commit_n = 2;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 2, "10.1 校验失败重新下载");
        t_eq_int(f.acked_n, 1, "10.2 第二轮成功后 ack");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_FAIL), 0, "10.3 中途失败不播报占位");
    }

    /* 11. 两轮校验都不过：认输（对象本身坏了） */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0009", 25, ASSET_A);
        f.commit[0] = CE_RETRY;
        f.commit[1] = CE_RETRY;
        f.commit_n = 2;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 2, "11.1 只重下两轮，不做无限循环");
        t_eq_int(f.acked_n, 1, "11.2 对象损坏必须 ack（重试不会自愈）");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_FAIL), 1, "11.3 播报占位");
    }

    /* 12. ack 失败自愈：下一轮同一条命令判 DUP → 补 ack，不重新下载 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0010", 26, ASSET_A);
        f.ack[0] = CE_OFFLINE;
        f.ack[1] = CE_OK;
        f.ack_n = 2;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int((long)ce.poll_due_ms, (long)(now + CE_ACK_RETRY_MS), "12.1 ack 失败后 2s 重来");
        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 1, "12.2 只下载一次");
        t_eq_int(f.acked_n, 0, "12.3 失败的 ack 不计入成功闭环");

        /* 服务端把同一条给回来 */
        f.poll_n = 1;
        f.poll_i = 0;
        f.log_n = 0;
        now += CE_ACK_RETRY_MS;
        run_to_wait(&f, &ce, &now);
        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 0, "12.4 重来不重新下载");
        t_eq_int(f.ack_calls, 2, "12.5 补了一次 ack");
        t_eq_int(f.acked_n, 1, "12.6 补 ack 成功");
        t_eq_int((long)ce.stat_acked, 1, "12.7 只记一次成功闭环");
    }

    /* 13. 退避曲线：3/6/12/24/30/30 封顶 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        f.poll[0].r = CE_OFFLINE;
        f.poll_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        static const uint32_t want[] = { 3000, 6000, 12000, 24000, 30000, 30000 };
        bool ok = true;
        uint32_t now = 0;
        for (int i = 0; i < 6; i++) {
            run_to_wait(&f, &ce, &now);
            if (ce.poll_due_ms != now + want[i]) {
                ok = false;
            }
            now = ce.poll_due_ms;
        }
        t_true(ok, "13.1 退避 3→6→12→24→30→30 封顶");
    }

    /* 14. 未配对：60s 一次的静默等待 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        f.poll[0].r = CE_UNPAIRED;
        f.poll_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);
        t_eq_int((long)ce.poll_due_ms, (long)(now + CE_UNPAIRED_BACKOFF_MS), "14.1 未配对 60s 一次");
    }

    /* 15. 设备被解绑：清空命令窗口 + 播报 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        (void)cmd_gate_admit(99, "cmd-orphan");
        f.poll[0].r = CE_FATAL;
        f.poll_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(count_signal(&f, CE_SIG_DEVICE_UNBOUND), 1, "15.1 播报被解绑");
        t_eq_int((long)cmd_gate_floor(), 0, "15.2 命令窗口被清空");
        t_eq_int((long)ce.poll_due_ms, (long)(now + CE_UNPAIRED_BACKOFF_MS), "15.3 回到长间隔");
    }

    /* 16. 卡住超过 20s：兜底放弃，不 ack */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        script_one(&f, "cmd-0011", 30, ASSET_A);
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        uint32_t now = 0;
        t_eq_int(step(&f, &ce, now), CE_ACT_POLL, "16.1 poll");
        t_eq_int(step(&f, &ce, now), CE_ACT_RESERVE, "16.2 reserve");
        t_eq_int(step(&f, &ce, now), CE_ACT_TICKET, "16.3 ticket");

        /* 下载这一步迟迟不返回：回来的时刻已经过了 20s 兜底 */
        uint32_t late = now + CE_JOB_DEADLINE_MS + 1;
        step(&f, &ce, late); /* 发下载 */
        t_eq_int(f.acked_n, 0, "16.4 超时放弃不 ack");
        t_eq_int((long)ce.state, (long)CE_IDLE, "16.5 回到空闲等下一轮");
        t_true(!cmd_gate_seen("cmd-0011"), "16.6 同样要把命令移出窗口");
    }

    /* 17. purge_all：不下载，清缓存后 ack */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        f.poll[0].r = CE_OK;
        f.poll[0].id = "cmd-purge";
        f.poll[0].gen = 40;
        f.poll[0].type = CE_TYPE_PURGE_ALL;
        f.poll[0].count = 0;
        f.poll_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(count_action(&f, CE_ACT_PURGE), 1, "17.1 清缓存被调用");
        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 0, "17.2 不下载");
        t_eq_int(f.acked_n, 1, "17.3 清完 ack");
    }

    /* 18. 不认识的命令类型：ack 掉，不刷失败提示 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        f.poll[0].r = CE_OK;
        f.poll[0].id = "cmd-unknown";
        f.poll[0].gen = 41;
        f.poll[0].type = "prefetch";
        f.poll[0].count = 1;
        f.poll[0].asset = ASSET_A;
        f.poll_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);

        t_eq_int(f.acked_n, 1, "18.1 不支持的类型 ack 掉（否则每 10s 重投刷日志）");
        t_eq_int(count_signal(&f, CE_SIG_PHOTO_FAIL), 0, "18.2 不播报「照片显示不了」");
    }

    /* 19. 命令没有 asset：致命，ack 收场 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        f.poll[0].r = CE_OK;
        f.poll[0].id = "cmd-empty";
        f.poll[0].gen = 42;
        f.poll[0].type = CE_TYPE_SHOW_ASSETS;
        f.poll[0].count = 0;
        f.poll_n = 1;
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);
        uint32_t now = 0;
        run_to_wait(&f, &ce, &now);
        t_eq_int(f.acked_n, 1, "19.1 空 asset 列表 ack 掉");
        t_eq_int(count_action(&f, CE_ACT_DOWNLOAD), 0, "19.2 不下载");
    }

    /* 20. kick：提前拉一次，但 500ms 内连发只认一次 */
    {
        fake_t f;
        fake_reset(&f);
        cmd_gate_reset();
        cmd_exec_ports_t ports = make_ports(&f);
        cmd_exec_t ce;
        cmd_exec_init(&ce, &ports);

        uint32_t now = 0;
        run_to_wait(&f, &ce, &now); /* 第一次拉取，空队列 → 10s 后 */
        /* 不写死秒数：轮询间隔是策略参数，写死等于每调一次就修一次测试 */
        t_eq_int((long)ce.poll_due_ms, (long)CE_POLL_INTERVAL_MS, "20.1 空队列后按空闲间隔心跳");

        now = 1000;
        cmd_exec_kick(&ce);
        t_eq_int(cmd_exec_next(&ce, now, &((uint32_t){0})), CE_ACT_POLL, "20.2 催办立即拉");
        run_to_wait(&f, &ce, &now);

        cmd_exec_kick(&ce);
        t_eq_int(cmd_exec_next(&ce, 1200, &((uint32_t){0})), CE_ACT_WAIT, "20.3 500ms 内连发不重复拉");
        t_eq_int(cmd_exec_next(&ce, 1600, &((uint32_t){0})), CE_ACT_POLL, "20.4 间隔够了才生效");
    }

    return t_summary();
}
