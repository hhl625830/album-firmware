/**
 * cmd_exec.c — 命令执行机（见 cmd_exec.h）
 *
 * 全文件只有状态迁移，没有任何 IO：端口调用由调用方做，结果回灌进来。
 * 每个 case 上方的注释写的是「为什么这么处置」，因为这里的每一条分支
 * 对应一种现场故障，改错一条的表现都是「手机上点了，相框没反应」。
 */
#include "cmd_exec.h"

#include <stdio.h>
#include <string.h>

#include "cmd_gate.h"

/* ------------------------------------------------------------------ 小工具 */

/* 回绕安全的先后比较：先转有符号差值，uint32 毫秒计数跨过 49 天也不会错判 */
static bool reached(uint32_t now_ms, uint32_t deadline_ms)
{
    return (int32_t)(now_ms - deadline_ms) >= 0;
}

static uint32_t ms_until(uint32_t now_ms, uint32_t deadline_ms)
{
    if (reached(now_ms, deadline_ms)) {
        return 0;
    }
    return deadline_ms - now_ms;
}

static void emit(cmd_exec_t *ce, ce_signal_t sig)
{
    if (ce->ports != NULL && ce->ports->emit != NULL) {
        ce->ports->emit(ce->ports->user, sig);
    }
}

static void job_clear(cmd_exec_t *ce)
{
    memset(&ce->job, 0, sizeof(ce->job));
    ce->attempts = 0;
    ce->commit_rounds = 0;
    ce->ack_result = CE_ACK_IGNORED;
}

/* 退避翻倍：0 → MIN → 2×MIN → … → MAX */
static void backoff_grow(cmd_exec_t *ce)
{
    if (ce->poll_backoff_ms < CE_POLL_BACKOFF_MIN_MS) {
        ce->poll_backoff_ms = CE_POLL_BACKOFF_MIN_MS;
    } else if (ce->poll_backoff_ms < CE_POLL_BACKOFF_MAX_MS) {
        ce->poll_backoff_ms *= 2U;
        if (ce->poll_backoff_ms > CE_POLL_BACKOFF_MAX_MS) {
            ce->poll_backoff_ms = CE_POLL_BACKOFF_MAX_MS;
        }
    }
}

/* 放弃当前命令但**不 ack**：命令仍留在服务端未 ack 列表里，下一轮 poll 会再给回来。
 * 必须同时把它从准入窗口移出，否则下一轮会被判 DUP 而静默补 ack 吞掉（见 cmd_gate.h）。 */
static void job_abandon(cmd_exec_t *ce, uint32_t now_ms)
{
    cmd_gate_forget(ce->job.command_id);
    ce->stat_retries++;
    backoff_grow(ce);
    ce->state = CE_IDLE;
    ce->poll_due_ms = now_ms + ce->poll_backoff_ms;
    job_clear(ce);
}

/* 致命失败：重试无用，必须 ack 收场，否则这条命令每 10 秒重投一次卡在队头 */
static void job_fail(cmd_exec_t *ce, bool photo_fail)
{
    ce->stat_failed++;
    ce->ack_result = CE_ACK_FAILED;
    if (photo_fail) {
        emit(ce, CE_SIG_PHOTO_FAIL);
    }
    ce->state = CE_ACK;
}

static void remember_result(cmd_exec_t *ce)
{
    snprintf(ce->last_result_command_id, sizeof(ce->last_result_command_id), "%s",
             ce->job.command_id);
    ce->last_result = ce->ack_result;
}

/* ------------------------------------------------------------------ 各步 */

static void on_poll(cmd_exec_t *ce, uint32_t now_ms, ce_result_t r)
{
    ce->stat_polls++;
    ce->last_poll_ms = now_ms;

    switch (r) {
    case CE_OK: {
        ce->poll_backoff_ms = 0;
        ce->job_started_ms = now_ms;
        ce->attempts = 0;
        ce->commit_rounds = 0;
        ce->ack_result = CE_ACK_IGNORED;
        ce->stat_commands++;

        switch (cmd_gate_admit(ce->job.generation, ce->job.command_id)) {
        case CMD_GATE_ACCEPT:
            emit(ce, CE_SIG_CMD_ACCEPTED);
            if (strcmp(ce->job.type, CE_TYPE_PURGE_ALL) == 0) {
                ce->state = CE_PURGE;
                break;
            }
            if (strcmp(ce->job.type, CE_TYPE_SHOW_ASSETS) != 0) {
                /* 不认识的类型：ack 掉并记日志。留着只会每 10 秒重投刷日志，
                 * 而设备也确实做不了（新版固件才会执行它，那时自然重投回来）。 */
                job_fail(ce, false);
                break;
            }
            if (ce->job.asset_id[0] == '\0') {
                /* 命令合法但没有对象：一张也展示不了，属致命，ack 掉 */
                job_fail(ce, true);
                break;
            }
            if (ce->ports->cached != NULL &&
                ce->ports->cached(ce->ports->user, ce->job.asset_id)) {
                /* 命中缓存：跳过换凭证/下载/校验三步，直接交给展示层。
                 * 这是「同一张照片第二次下发」的常态（用户在手机上反复点同一张）。 */
                ce->state = CE_SHOW;
                break;
            }
            /* 走到这里 = 这张 L1 不在缓存，接下来要换凭证 + 下载 + 校验，
             * 真机上是 1~3 秒。期间屏幕若一直停在旧图，用户读成「点了没反应」
             * 就会再点一次。先播报加载态，把「等待」变成「已知在进行」。
             * 命中缓存的路径在上面直接跳 CE_SHOW，不会闪占位。 */
            emit(ce, CE_SIG_PHOTO_LOADING);
            ce->state = CE_RESERVE;
            break;

        case CMD_GATE_DUP:
            /* 已经执行过 / 已被更新的命令取代。**照常 ack**：
             * 不 ack 的话云端认定没送到，会一直重投到设备重启。 */
            ce->ack_result =
                strcmp(ce->job.command_id, ce->last_result_command_id) == 0
                    ? ce->last_result
                    : CE_ACK_IGNORED;
            ce->state = CE_ACK;
            break;

        case CMD_GATE_STALE:
            /* 旧命令没有被展示；ack 仅用于清理，不能覆盖云端的当前展示记录。 */
            ce->ack_result = CE_ACK_IGNORED;
            ce->state = CE_ACK;
            break;

        case CMD_GATE_INVALID:
        default:
            /* 端口已过滤不可解析条目，走到这里说明 id 本身不合法（空/超长）：无 id 可 ack。
             * 用固定长退避而不是翻倍，避免队头一条坏数据把轮询节拍拖到 30s。 */
            ce->stat_failed++;
            ce->state = CE_IDLE;
            ce->poll_due_ms = now_ms + CE_POLL_BACKOFF_MAX_MS;
            job_clear(ce);
            break;
        }
        break;
    }

    case CE_EMPTY:
        /* 队列空了：回到心跳节律。这里是唯一会把退避归零的地方 */
        ce->poll_backoff_ms = 0;
        ce->state = CE_IDLE;
        ce->poll_due_ms = now_ms + CE_POLL_INTERVAL_MS;
        break;

    case CE_UNPAIRED:
        ce->stat_offline++;
        ce->state = CE_IDLE;
        ce->poll_due_ms = now_ms + CE_UNPAIRED_BACKOFF_MS;
        break;

    case CE_OFFLINE:
    case CE_RETRY:
        ce->stat_offline++;
        backoff_grow(ce);
        ce->state = CE_IDLE;
        ce->poll_due_ms = now_ms + ce->poll_backoff_ms;
        break;

    case CE_FATAL:
        /* 404 = 设备被解绑 / 凭据已清：本地命令窗口全部作废，等重新配对 */
        ce->stat_offline++;
        cmd_gate_reset();
        emit(ce, CE_SIG_DEVICE_UNBOUND);
        ce->state = CE_IDLE;
        ce->poll_due_ms = now_ms + CE_UNPAIRED_BACKOFF_MS;
        break;

    default:
        job_abandon(ce, now_ms);
        break;
    }
}

/* 一步失败后的统一处置：可重试就原地再来一次，否则放弃（不 ack）等下一轮 */
static void step_failed(cmd_exec_t *ce, uint32_t now_ms, ce_result_t r, ce_state_t retry_state)
{
    switch (r) {
    case CE_OFFLINE:
    case CE_UNPAIRED:
        ce->stat_offline++;
        job_abandon(ce, now_ms); /* 网络问题不消耗尝试次数：整条下一轮重来 */
        break;

    case CE_RETRY:
        ce->attempts++;
        if (ce->attempts < CE_STEP_ATTEMPTS) {
            ce->stat_retries++;
            ce->state = retry_state; /* 原地重试同一步 */
        } else {
            job_abandon(ce, now_ms);
        }
        break;

    case CE_FATAL:
    default:
        job_fail(ce, true);
        break;
    }
}

/* --------------------------------------------------------------- 公开接口 */

void cmd_exec_init(cmd_exec_t *ce, const cmd_exec_ports_t *ports)
{
    if (ce == NULL) {
        return;
    }
    memset(ce, 0, sizeof(*ce));
    ce->ports = ports;
    ce->state = CE_IDLE;
    ce->poll_due_ms = 0; /* 上电即拉一次，不等一个心跳周期 */
}

void cmd_exec_kick(cmd_exec_t *ce)
{
    if (ce == NULL) {
        return;
    }
    /* 只置意图，不由这个函数判断能不能立刻跑：
     * 催办上限（CE_KICK_MIN_GAP_MS）必须在 next() 里算，那里才有 now_ms。 */
    ce->kick_pending = true;
}

const cmd_exec_job_t *cmd_exec_job(const cmd_exec_t *ce)
{
    return (ce == NULL) ? NULL : &ce->job;
}

ce_action_t cmd_exec_next(cmd_exec_t *ce, uint32_t now_ms, uint32_t *out_sleep_ms)
{
    if (out_sleep_ms != NULL) {
        *out_sleep_ms = 0;
    }
    if (ce == NULL || ce->ports == NULL) {
        return CE_ACT_WAIT;
    }

    if (ce->state == CE_IDLE) {
        /* 催办：把下一次轮询提到现在。退避值不清零 —— 离线时被反复催醒不该变成风暴。
         * 意图在「距上次轮询不足 500ms」时**保留不丢弃**：丢了就等于用户按了没反应。 */
        if (ce->kick_pending && reached(now_ms, ce->last_poll_ms + CE_KICK_MIN_GAP_MS)) {
            ce->kick_pending = false;
            ce->poll_due_ms = now_ms;
        }
        if (reached(now_ms, ce->poll_due_ms)) {
            ce->state = CE_POLL;
            return CE_ACT_POLL;
        }
        if (out_sleep_ms != NULL) {
            uint32_t sleep_ms = ms_until(now_ms, ce->poll_due_ms);
            if (sleep_ms == 0) {
                sleep_ms = 1;
            }
            *out_sleep_ms = sleep_ms;
        }
        return CE_ACT_WAIT;
    }

    if (ce->state == CE_RENDER) {
        const uint32_t deadline = ce->job_started_ms + CE_JOB_DEADLINE_MS;
        if (reached(now_ms, deadline)) {
            job_fail(ce, true);
            return CE_ACT_ACK;
        }
        if (out_sleep_ms != NULL) {
            *out_sleep_ms = ms_until(now_ms, deadline);
        }
        return CE_ACT_WAIT_RENDER;
    }

    switch (ce->state) {
    case CE_RESERVE:  return CE_ACT_RESERVE;
    case CE_TICKET:   return CE_ACT_TICKET;
    case CE_DOWNLOAD: return CE_ACT_DOWNLOAD;
    case CE_COMMIT:   return CE_ACT_COMMIT;
    case CE_PURGE:    return CE_ACT_PURGE;
    case CE_SHOW:     return CE_ACT_SHOW;
    case CE_ACK:      return CE_ACT_ACK;
    case CE_POLL:     return CE_ACT_POLL;
    case CE_IDLE:
    default:
        break;
    }
    return CE_ACT_WAIT;
}

void cmd_exec_result(cmd_exec_t *ce, uint32_t now_ms, ce_result_t result)
{
    if (ce == NULL) {
        return;
    }

    /* 单条命令兜底：卡在同一张图上超过 20s 就放弃（不 ack，下一轮重来）。
     * CE_ACK 不在其列：ack 失败的重试路径自带 2s 间隔且靠 DUP 自愈，不需要超时。 */
    if (ce->state >= CE_RESERVE && ce->state <= CE_RENDER &&
        reached(now_ms, ce->job_started_ms + CE_JOB_DEADLINE_MS)) {
        job_abandon(ce, now_ms);
        return;
    }

    switch (ce->state) {
    case CE_POLL:
        on_poll(ce, now_ms, result);
        break;

    case CE_RESERVE:
        if (result == CE_OK) {
            ce->attempts = 0;
            ce->state = CE_TICKET;
        } else {
            /* 腾不出空间属致命（清完缓存还不够）；断网属临时 */
            step_failed(ce, now_ms, result, CE_RESERVE);
        }
        break;

    case CE_TICKET:
        if (result == CE_OK) {
            ce->attempts = 0;
            ce->state = CE_DOWNLOAD;
        } else {
            /* FATAL（照片已被删除）→ ack 掉，别让它堵住后面所有命令 */
            step_failed(ce, now_ms, result, CE_TICKET);
        }
        break;

    case CE_DOWNLOAD:
        if (result == CE_OK) {
            ce->attempts = 0;
            ce->state = CE_COMMIT;
        } else {
            step_failed(ce, now_ms, result, CE_DOWNLOAD);
        }
        break;

    case CE_COMMIT:
        if (result == CE_OK) {
            ce->attempts = 0;
            ce->state = CE_SHOW;
        } else if (result == CE_RETRY) {
            /* 长度不符 / 校验不过 = 下到的字节不对，重下一轮才有意义 */
            ce->commit_rounds++;
            if (ce->commit_rounds < CE_COMMIT_ROUNDS) {
                ce->attempts = 0;
                ce->stat_retries++;
                ce->state = CE_DOWNLOAD;
            } else {
                /* 两轮都不对：对象本身坏了，重试不会自愈 → ack 收场 + 占位图 */
                job_fail(ce, true);
            }
        } else if (result == CE_OFFLINE || result == CE_UNPAIRED) {
            ce->stat_offline++;
            job_abandon(ce, now_ms);
        } else {
            job_fail(ce, true);
        }
        break;

    case CE_PURGE:
        if (result == CE_OK) {
            ce->attempts = 0;
            ce->state = CE_ACK;
        } else {
            step_failed(ce, now_ms, result, CE_PURGE);
        }
        break;

    case CE_SHOW:
        if (result == CE_OK) {
            ce->state = CE_RENDER;
        } else {
            /* 照片已在 SD 上，展示层失败重来也一样 → 记失败并 ack，不堵队列 */
            job_fail(ce, true);
        }
        break;

    case CE_ACK:
        remember_result(ce);
        if (result == CE_OK) {
            emit(ce, CE_SIG_CMD_ACKED);
            ce->stat_acked++;
            ce->state = CE_IDLE;
            ce->poll_backoff_ms = 0;
            /* 立刻再拉一次：一次 poll 只执行一条，队列还有命令时不必等一个心跳周期 */
            ce->poll_due_ms = now_ms;
            job_clear(ce);
        } else {
            /* ack 没成功：命令仍在服务端未 ack 列表里。下一轮 poll 会把它给回来，
             * 准入闸门判 DUP → 补 ack。不需要本地记住任何东西。 */
            ce->stat_retries++;
            ce->state = CE_IDLE;
            ce->poll_due_ms = now_ms + CE_ACK_RETRY_MS;
            job_clear(ce);
        }

        break;

    case CE_IDLE:
    default:
        break;
    }
}

void cmd_exec_render_result(cmd_exec_t *ce, uint32_t now_ms, uint32_t revision, bool success)
{
    if (ce == NULL || ce->state != CE_RENDER || ce->job.render_revision != revision) {
        return;
    }
    if (reached(now_ms, ce->job_started_ms + CE_JOB_DEADLINE_MS)) {
        job_fail(ce, true);
        return;
    }

    if (success) {
        ce->ack_result = CE_ACK_DISPLAYED;
        emit(ce, CE_SIG_PHOTO_READY);
        ce->state = CE_ACK;
    } else {
        /*
         * 首帧解码失败不再立刻判死刑。实测现场：L1 刚落盘 / PSRAM 抖动时
         * 第一帧 photo_view_load() 会失败，但 display 已 reset 并在下一帧
         * 重试同一 revision，几百毫秒后照片就正常亮了。旧逻辑在这时已经
         * ack failed，云端/小程序显示「无法解码这张照片」，而相框其实亮着——
         * 用户看到的就是「先说失败、几秒后又显示」。
         *
         * 这里只记一次重试，继续留在 CE_RENDER：下一帧成功会走上面的
         * displayed；真的一直失败，由 cmd_exec_next() 的 20s deadline
         * 收敛到 failed，不会悬挂。
         */
        ce->stat_retries++;
    }
}