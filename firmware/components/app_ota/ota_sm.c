/**
 * ota_sm.c — 判定与分片下载状态机（见 ota_sm.h 的四条事故清单）
 */
#include "ota_sm.h"

#include <string.h>

/* ================================================================ 纯判定 */

uint32_t ota_backoff_ms(uint8_t attempt)
{
    uint32_t ms = OTA_BACKOFF_MIN_MS;
    for (uint8_t i = 0; i < attempt && ms < OTA_BACKOFF_MAX_MS; i++) {
        ms *= 2U;
    }
    return (ms > OTA_BACKOFF_MAX_MS) ? OTA_BACKOFF_MAX_MS : ms;
}

uint8_t ota_progress_pct(uint32_t done, uint32_t total, uint8_t prev)
{
    if (prev > 100U) {
        prev = 100U;
    }
    if (total == 0U) {
        return prev;
    }
    uint32_t pct = (uint32_t)(((uint64_t)done * 100ULL) / (uint64_t)total);
    if (pct > 100U) {
        pct = 100U;
    }
    /* 单调不减：续传回退、Range 重开都会让 done 变小，进度条倒退会让人去拔电源 */
    return (pct > prev) ? (uint8_t)pct : prev;
}

ota_verdict_t ota_gate(const ota_gate_in_t *in)
{
    if (in == NULL) {
        return OTA_GIVE_UP;
    }
    /* 1. 永远不该升：版本不更新（相等也算）→ 既是不需要，也是防重放旧清单降级 */
    if (in->manifest_version_code <= in->cur_version_code) {
        return OTA_SKIP_NOT_NEWER;
    }
    /* 2. 永远升不了：镜像超出槽容量。这类错误重试一百次都一样 */
    const uint32_t slot = (in->slot_bytes > 0U) ? in->slot_bytes : (uint32_t)OTA_IMAGE_HARD_MAX;
    if (in->manifest_size == 0U || in->manifest_size > slot) {
        return OTA_SKIP_TOO_LARGE;
    }
    /* 3. 现在不升 */
    if (!in->net_up) {
        return OTA_DEFER_OFFLINE;
    }
    if (in->attempt >= OTA_MAX_ATTEMPTS) {
        return OTA_GIVE_UP;
    }
    if (in->attempt > 0U && in->since_fail_ms < ota_backoff_ms((uint8_t)(in->attempt - 1U))) {
        return OTA_DEFER_BACKOFF;
    }
    if (in->busy) {
        return OTA_DEFER_BUSY;
    }
    return OTA_GO;
}

ota_boot_action_t ota_boot_verdict(bool pending_verify, ota_selftest_t selftest,
                                   bool ever_online, uint32_t uptime_ms)
{
    if (!pending_verify) {
        return OTA_BOOT_NONE;
    }
    if (selftest == OTA_SELFTEST_OK) {
        /* 联网过一次就够：证明新镜像的 Wi-Fi 栈是好的。
         * 注意判据是"曾经连上过"，不是"此刻在线" —— 升级后刚好赶上路由器重启，
         * 不该因此回滚。 */
        if (ever_online) {
            return OTA_BOOT_MARK_VALID;
        }
        /* 一直没网：兜底确认。否则断网家庭每次升级都回滚，永远升不上去 */
        return (uptime_ms >= OTA_BOOT_OFFLINE_MAX_MS) ? OTA_BOOT_MARK_VALID : OTA_BOOT_WAIT;
    }
    if (selftest == OTA_SELFTEST_FAIL) {
        /* 留一点时间把"升级未完成"画到屏上再重启，否则用户只看到黑屏闪一下 */
        return (uptime_ms >= OTA_BOOT_GRACE_MS) ? OTA_BOOT_ROLLBACK : OTA_BOOT_WAIT;
    }
    /* 自检卡住：卡住的自检本身也是缺陷，不能永远等下去 */
    return (uptime_ms >= OTA_BOOT_SELFTEST_MAX_MS) ? OTA_BOOT_ROLLBACK : OTA_BOOT_WAIT;
}

/* ================================================================ 状态机 */

static void emit_sig(ota_sm_t *sm, ota_signal_t sig, uint32_t value)
{
    if (sm->ports != NULL && sm->ports->emit != NULL) {
        sm->ports->emit(sm->ports->user, sig, value);
    }
}

void ota_sm_init(ota_sm_t *sm, const ota_ports_t *ports)
{
    if (sm == NULL) {
        return;
    }
    memset(sm, 0, sizeof(*sm));
    sm->ports = ports;
    sm->state = OTA_SM_IDLE;
    sm->after_abort = OTA_SM_IDLE;
    sm->next_check_ms = 0U; /* 上电即查，不等 24h */
    sm->fail = OTA_FAIL_NONE;
}

void ota_sm_set_env(ota_sm_t *sm, bool net_up, bool busy)
{
    if (sm == NULL) {
        return;
    }
    sm->net_up = net_up;
    sm->busy = busy;
}

void ota_sm_kick(ota_sm_t *sm, uint32_t now_ms)
{
    if (sm == NULL || sm->state != OTA_SM_IDLE) {
        return; /* 正在下载时催不得：中途重开会白白丢掉已写字节 */
    }
    sm->next_check_ms = now_ms;
}

/** 计数 + 退避 + 播报；调用方负责把 state 摆到 IDLE 或 ABORT */
static void fail_common(ota_sm_t *sm, uint32_t now_ms, ota_fail_t why)
{
    sm->fail = why;
    if (sm->fail_count < 255U) {
        sm->fail_count++;
    }
    sm->last_fail_ms = now_ms;
    if (sm->fail_count >= OTA_MAX_ATTEMPTS) {
        /* 连续失败到头：压到下次日检，别每小时重下 1MB 把用户的流量和 flash 磨掉 */
        sm->fail = OTA_FAIL_GAVE_UP;
        sm->next_check_ms = now_ms + OTA_CHECK_INTERVAL_MS;
        emit_sig(sm, OTA_SIG_FAILED, (uint32_t)OTA_FAIL_GAVE_UP);
        return;
    }
    sm->next_check_ms = now_ms + ota_backoff_ms((uint8_t)(sm->fail_count - 1U));
    emit_sig(sm, OTA_SIG_FAILED, (uint32_t)why);
}

/** 还没写过槽：直接回 IDLE */
static void fail_soft(ota_sm_t *sm, uint32_t now_ms, ota_fail_t why)
{
    sm->state = OTA_SM_IDLE;
    fail_common(sm, now_ms, why);
}

/** 已经动过槽：先 abort 再回 IDLE，绝不把半截镜像留在槽里 */
static void fail_after_abort(ota_sm_t *sm, uint32_t now_ms, ota_fail_t why)
{
    sm->after_abort = OTA_SM_IDLE;
    sm->state = OTA_SM_ABORT;
    fail_common(sm, now_ms, why);
}

ota_action_t ota_sm_next(ota_sm_t *sm, uint32_t now_ms, uint32_t *out_sleep_ms)
{
    if (out_sleep_ms != NULL) {
        *out_sleep_ms = 0U;
    }
    if (sm == NULL) {
        return OTA_ACT_WAIT;
    }

    switch (sm->state) {
    case OTA_SM_IDLE:
        if ((int32_t)(now_ms - sm->next_check_ms) < 0) {
            if (out_sleep_ms != NULL) {
                *out_sleep_ms = sm->next_check_ms - now_ms;
            }
            return OTA_ACT_WAIT;
        }
        sm->stat_checks++;
        /* 新一轮检查：进度与片内重试计数归零。**放在这里而不是 begin**，
         * 因为 Range 重开时也要再走一次 begin，那时进度高水位必须保住。 */
        sm->pct = 0U;
        sm->written = 0U;
        sm->restarts = 0U;
        sm->step_attempts = 0U;
        sm->state = OTA_SM_MANIFEST;
        return OTA_ACT_MANIFEST;

    case OTA_SM_CHUNK:
        /* 单片重试之间的最小间隔：失败返回可能只要 1ms，紧着打会把对方当攻击者 */
        if ((int32_t)(now_ms - sm->next_check_ms) < 0) {
            if (out_sleep_ms != NULL) {
                *out_sleep_ms = sm->next_check_ms - now_ms;
            }
            return OTA_ACT_WAIT;
        }
        /* 整轮兜底：卡在某一片不动时不能永远占着槽 */
        if ((int32_t)(now_ms - sm->round_start_ms) >= (int32_t)OTA_ROUND_DEADLINE_MS) {
            fail_after_abort(sm, now_ms, OTA_FAIL_DEADLINE);
            return OTA_ACT_ABORT;
        }
        return OTA_ACT_CHUNK;

    case OTA_SM_BEGIN:
        return OTA_ACT_BEGIN;
    case OTA_SM_WRITE:
        return OTA_ACT_WRITE;
    case OTA_SM_DIGEST:
        return OTA_ACT_DIGEST;
    case OTA_SM_FINISH:
        return OTA_ACT_FINISH;
    case OTA_SM_ABORT:
        return OTA_ACT_ABORT;
    case OTA_SM_READY:
        /* 新镜像已就绪，交给上层重启。**持续返回 READY 而不是只报一次**：
         * 万一这次重启被上层推迟（比如正在 ack 一条命令），下一个 tick 还要能重新发起。
         * 重启是幂等的，重复请求不会伤害什么；报一次就沉默才可能让设备永远停在旧镜像上。 */
        if (out_sleep_ms != NULL) {
            *out_sleep_ms = 1000U;
        }
        return OTA_ACT_READY;
    default:
        sm->state = OTA_SM_IDLE;
        return OTA_ACT_WAIT;
    }
}

static void on_manifest(ota_sm_t *sm, uint32_t now_ms, ota_result_t res)
{
    if (res == OTA_RES_RETRY) {
        fail_soft(sm, now_ms, OTA_FAIL_NET);
        return;
    }
    if (res == OTA_RES_NONE) {
        /* 已经是最新：一天后再看。这条路径大多数日子都会走，必须零噪音 */
        sm->state = OTA_SM_IDLE;
        sm->next_check_ms = now_ms + OTA_CHECK_INTERVAL_MS;
        return;
    }
    if (res != OTA_RES_OK) {
        /* 清单本身就是坏的：一天以后再试，重试没有意义（对方配置错了） */
        fail_soft(sm, now_ms, OTA_FAIL_MANIFEST_BAD);
        return;
    }

    ota_gate_in_t g;
    memset(&g, 0, sizeof(g));
    g.cur_version_code = sm->cur_version_code;
    g.manifest_version_code = sm->m.version_code;
    g.manifest_size = sm->m.size;
    g.slot_bytes = sm->slot_bytes;
    g.net_up = sm->net_up;
    g.busy = sm->busy;
    g.attempt = sm->fail_count;
    g.since_fail_ms = (sm->fail_count == 0U) ? UINT32_MAX : (now_ms - sm->last_fail_ms);

    switch (ota_gate(&g)) {
    case OTA_GO:
        emit_sig(sm, OTA_SIG_AVAILABLE, sm->m.version_code);
        sm->state = OTA_SM_BEGIN;
        break;
    case OTA_SKIP_NOT_NEWER:
        /* 常态：不播报、不计数，明天再看 */
        sm->state = OTA_SM_IDLE;
        sm->next_check_ms = now_ms + OTA_CHECK_INTERVAL_MS;
        break;
    case OTA_SKIP_TOO_LARGE:
        sm->fail = OTA_FAIL_TOO_LARGE;
        emit_sig(sm, OTA_SIG_FAILED, (uint32_t)OTA_FAIL_TOO_LARGE);
        sm->state = OTA_SM_IDLE;
        sm->next_check_ms = now_ms + OTA_CHECK_INTERVAL_MS;
        break;
    case OTA_DEFER_OFFLINE:
        sm->state = OTA_SM_IDLE;
        sm->next_check_ms = now_ms + OTA_BACKOFF_MIN_MS;
        break;
    case OTA_DEFER_BUSY:
        sm->state = OTA_SM_IDLE;
        sm->next_check_ms = now_ms + OTA_DEFER_RETRY_MS;
        break;
    case OTA_DEFER_BACKOFF:
        sm->state = OTA_SM_IDLE;
        sm->next_check_ms = sm->last_fail_ms + ota_backoff_ms((uint8_t)(sm->fail_count - 1U));
        break;
    case OTA_GIVE_UP:
    default:
        sm->fail = OTA_FAIL_GAVE_UP;
        emit_sig(sm, OTA_SIG_FAILED, (uint32_t)OTA_FAIL_GAVE_UP);
        sm->state = OTA_SM_IDLE;
        sm->next_check_ms = now_ms + OTA_CHECK_INTERVAL_MS;
        break;
    }
}

void ota_sm_result(ota_sm_t *sm, uint32_t now_ms, ota_result_t res)
{
    if (sm == NULL) {
        return;
    }

    switch (sm->state) {
    case OTA_SM_MANIFEST:
        on_manifest(sm, now_ms, res);
        break;

    case OTA_SM_BEGIN:
        if (res == OTA_RES_OK) {
            sm->written = 0U;
            sm->step_attempts = 0U;
            sm->round_start_ms = now_ms;
            sm->next_check_ms = now_ms;
            /* 播当前高水位而不是 0：Range 重开时进度不能跳回零 */
            emit_sig(sm, OTA_SIG_PROGRESS, sm->pct);
            sm->state = OTA_SM_CHUNK;
        } else if (res == OTA_RES_RETRY) {
            fail_soft(sm, now_ms, OTA_FAIL_NET);
        } else {
            fail_soft(sm, now_ms, OTA_FAIL_IMAGE);
        }
        break;

    case OTA_SM_CHUNK:
        if (res == OTA_RES_RANGE) {
            /* 带 Range 却回了整份：已写内容作废。abort 后重新 begin，从 0 来 */
            if (sm->restarts >= OTA_MAX_RESTARTS) {
                fail_after_abort(sm, now_ms, OTA_FAIL_RANGE);
                break;
            }
            sm->restarts++;
            sm->written = 0U;
            /* pct 故意不重置：那是高水位，屏上不许倒退 */
            sm->after_abort = OTA_SM_BEGIN;
            sm->state = OTA_SM_ABORT;
            break;
        }
        if (res == OTA_RES_RETRY) {
            sm->step_attempts++;
            if (sm->step_attempts >= OTA_STEP_ATTEMPTS) {
                fail_after_abort(sm, now_ms, OTA_FAIL_NET);
                break;
            }
            sm->next_check_ms = now_ms + 2000U;
            break;
        }
        if (res != OTA_RES_OK) {
            fail_after_abort(sm, now_ms, OTA_FAIL_NET);
            break;
        }
        if (sm->chunk.buf == NULL || sm->chunk.len == 0U) {
            /* 空响应不是成功：当作一次临时失败，别把它写进槽（会直接跳片） */
            sm->step_attempts++;
            if (sm->step_attempts >= OTA_STEP_ATTEMPTS) {
                fail_after_abort(sm, now_ms, OTA_FAIL_NET);
                break;
            }
            sm->next_check_ms = now_ms + 2000U;
            break;
        }
        if (sm->chunk.len > sm->m.size - sm->written) {
            /* 对方给的比清单声明的多：继续写会越过镜像边界，把槽写坏 */
            fail_after_abort(sm, now_ms, OTA_FAIL_OVERRUN);
            break;
        }
        sm->stat_chunks++;
        sm->state = OTA_SM_WRITE;
        break;

    case OTA_SM_WRITE:
        if (res != OTA_RES_OK) {
            /* 写 flash 失败后不能"接着上次写"：分片边界不可信，整轮重来 */
            fail_after_abort(sm, now_ms, OTA_FAIL_IMAGE);
            break;
        }
        sm->written += sm->chunk.len;
        sm->stat_bytes += sm->chunk.len;
        sm->step_attempts = 0U;
        {
            const uint8_t pct = ota_progress_pct(sm->written, sm->m.size, sm->pct);
            if (pct != sm->pct) {
                sm->pct = pct;
                emit_sig(sm, OTA_SIG_PROGRESS, pct);
            }
        }
        sm->state = (sm->written >= sm->m.size) ? OTA_SM_DIGEST : OTA_SM_CHUNK;
        sm->next_check_ms = now_ms;
        break;

    case OTA_SM_DIGEST:
        if (res == OTA_RES_OK && ota_sha256_equal(sm->digest_hex, sm->m.sha256)) {
            sm->state = OTA_SM_FINISH;
            break;
        }
        /* 摘要不符：字节是坏的。**必须在 esp_ota_end 之前发现**，
         * 否则分区已被标成可启动，只能指望用户重启才回滚。 */
        fail_after_abort(sm, now_ms, OTA_FAIL_DIGEST);
        break;

    case OTA_SM_FINISH:
        if (res == OTA_RES_OK) {
            sm->state = OTA_SM_READY;
            sm->fail_count = 0U;
            emit_sig(sm, OTA_SIG_READY, sm->m.version_code);
            break;
        }
        fail_after_abort(sm, now_ms, OTA_FAIL_IMAGE);
        break;

    case OTA_SM_ABORT:
        /* abort 的返回值不重要：目标是把槽标成不可启动 */
        sm->state = sm->after_abort;
        sm->after_abort = OTA_SM_IDLE;
        break;

    default:
        break;
    }
}
