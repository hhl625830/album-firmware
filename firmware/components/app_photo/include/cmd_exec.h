/**
 * cmd_exec.h — 设备侧命令执行机（技术方案 §4.8 命令主链路）
 *
 * 解决的问题：一条「设为相框当前照片」的命令，设备侧要走六步阻塞 IO
 * （拉 pending → 腾空间 → 换凭证 → 下载 → 落盘校验 → 交展示 → ack）。
 * 把它写成一段直筒子函数，所有超时、重试、放弃、退避策略都会埋在任务里，
 * 只能靠真机 + 运气验证；而这里每一块的失败语义都不一样：
 *
 *   断网       → 命令**不能 ack**，留着下一轮重试（用户只是晚点看到照片）
 *   对象已删   → 必须 ack，否则这条命令每 10 秒重投一次，永远堵在队头
 *   校验不过   → 重下一轮（字节错，不是对象错）；两轮仍错才认输
 *   ack 丢了   → 自愈：下一轮 poll 会返回同一条，准入闸门判 DUP → 补 ack
 *
 * 所以本模块是**纯状态机 + 端口契约**：它只决定「下一步调哪个端口、拿到这个
 * 结果之后怎么走」，一个字节的 IO 都不做。端口由 app_photo.c 用真实网络/SD 实现，
 * 单测里换成假端口 + 假时钟，于是「下载到 80% 断网」「ack 连续失败」「对象损坏」
 * 这些只能在现场偶遇的分支，变成每次提交必现的用例。
 *
 * 三条不可违反的规则：
 *   1. **先执行后 ack**：照片没上屏就不 ack。反过来一旦执行失败，这条命令就永远消失。
 *   2. **必须 ack 的三种情况**：执行成功、DUP、STALE、以及重试无用的致命失败。
 *      不 ack 的只有一类：**临时性失败（断网/超时/忙）**——它们下一轮会自己好。
 *   3. **设备不持久化待执行命令**：未 ack 的命令下一次 poll 服务端还会给回来，
 *      断电重启后自然恢复，不需要本地队列，也就没有「本地队列和云端不一致」这种 bug。
 *
 * 本文件不依赖任何 ESP-IDF / FreeRTOS 头文件，host 可单测（infra/ci/check_fw_host.sh）。
 * 线程约束：单线程驱动（只允许 app_photo 任务调用），内部无锁。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- 策略参数 */

/**
 * 空闲轮询间隔。轮询即心跳（服务端 last_seen 窗口 120s）。
 *
 * 曾经是 10s。问题不在心跳，在**用户可感知的延迟**：命令只能靠轮询取回，
 * 手机点完到相框知道，最坏要等满一个间隔，再叠加 L1 下载 1~2s。真机症状是
 * 「点一下屏幕纹丝不动（最长 12s）→ 以为没生效 → 再点一下 → 第二下恰好赶上
 * 轮询，于是『不到 2 秒就切了』」，用户结论成了「要点两下」。
 *
 * 3s 把最坏等待压到 3s + 下载。代价是请求量 ×3.3（单台 28800 次/天）：
 * 相框是常电摆放设备、家庭级部署 1~3 台，这个量对后端与射频都可忽略；
 * 换来的是「点了就有反应」。若将来接了推送通道（EV_CMD_NUDGE 的 broker），
 * 这里应该回到 10s 甚至更长。
 */
#define CE_POLL_INTERVAL_MS       3000U
/** 失败退避：3s 起翻倍，30s 封顶。Wi-Fi 重连退避是 1/2/4/8/30s，这里略慢一点避免叠加抖动 */
#define CE_POLL_BACKOFF_MIN_MS    3000U
#define CE_POLL_BACKOFF_MAX_MS   30000U
/** 未配对：没有凭据时每 3 秒敲门只会刷错误日志，固定 60s 一次 */
#define CE_UNPAIRED_BACKOFF_MS   60000U
/** ack 失败后重试间隔：下一轮 poll 会把同一条命令给回来（DUP → 补 ack） */
#define CE_ACK_RETRY_MS           2000U
/** 单条命令耗时兜底。不是性能预算（P95 目标是 1.5s），是防「卡在某一步不动」 */
#define CE_JOB_DEADLINE_MS       20000U
/** 单步最多尝试次数（含首次）。两步就够：第三次开始通常是问题不在网络 */
#define CE_STEP_ATTEMPTS             2U
/** 校验失败后重下轮数上限 */
#define CE_COMMIT_ROUNDS             2U
/** kick 最小间隔：外部通知可能连发，别让它退化成紧密循环 */
#define CE_KICK_MIN_GAP_MS         500U

/* ---------------------------------------------------------------- 定长字段 */

#define CE_CMD_ID_MAX   40U  /* uuid 36 + NUL */
#define CE_TYPE_MAX     16U
#define CE_ASSET_ID_MAX 40U
#define CE_URL_MAX     512U  /* 预签名 URL 实测 ~300 字节，对象存储换域名也够 */

#define CE_TYPE_SHOW_ASSETS "show_assets"
#define CE_TYPE_PURGE_ALL   "purge_all"
#define CE_LAYER_L1         "L1"

/* ---------------------------------------------------------------- 端口契约 */

/** 端口返回值。每个值对应一种**处置方式**，不是一种错误码 */
typedef enum {
    CE_OK = 0,   /* 成功（poll 时表示拿到了命令） */
    CE_EMPTY,    /* 仅 poll：队列为空，没有待执行命令 */
    CE_RETRY,    /* 临时失败，可以考虑原地再来一次 */
    CE_OFFLINE,  /* 无网 / 超时：不消耗尝试次数，退避后整条重来，且**不 ack** */
    CE_UNPAIRED, /* 未配对 / 凭据无效：长时间退避，别敲门 */
    CE_FATAL     /* 重试无用（404、对象损坏、类型不支持）：**必须 ack**，否则永远重投 */
} ce_result_t;

typedef enum {
    CE_ACT_WAIT = 0, /* 无事可做，按 *sleep_ms 睡 */
    CE_ACT_WAIT_RENDER, /* 等待显示层对当前 asset 的渲染回执 */
    CE_ACT_POLL,
    CE_ACT_RESERVE,
    CE_ACT_TICKET,
    CE_ACT_DOWNLOAD,
    CE_ACT_COMMIT,
    CE_ACT_PURGE,
    CE_ACT_SHOW,
    CE_ACT_ACK
} ce_action_t;

/** 引擎对外播报（端口实现里转成事件总线上的事件） */
typedef enum {
    CE_SIG_CMD_ACCEPTED = 0, /* 准入通过，开始执行一条命令 */
    CE_SIG_CMD_ACKED,        /* 已 ack，命令闭环 */
    CE_SIG_PHOTO_READY,      /* 照片已落盘并交给展示层 */
    CE_SIG_PHOTO_FAIL,       /* 这张照片显示不了（占位 + 跳过） */
    CE_SIG_DEVICE_UNBOUND,   /* 设备被解绑，需重新配对 */
    /*
     * 命令要下载还没落盘的 L1：先让屏进加载态。
     * 追加在末尾而不是插在 PHOTO_READY 前面 —— 枚举值已被 host 测试与日志
     * 口径引用，挪动位置等于改已有语义，只为读起来顺不值得。
     *
     * 只在「确实要下载」时才播报：命中缓存时下载/校验整段被跳过，
     * 播报加载态会让屏白白闪一下占位。
     */
    CE_SIG_PHOTO_LOADING
} ce_signal_t;

typedef enum {
    CE_IDLE = 0,
    CE_POLL,
    CE_RESERVE,
    CE_TICKET,
    CE_DOWNLOAD,
    CE_COMMIT,
    CE_PURGE,
    CE_SHOW,
    CE_RENDER,
    CE_ACK
} ce_state_t;

typedef enum {
    CE_ACK_IGNORED = 0, /* 未执行展示（旧命令/不支持的命令/非展示命令） */
    CE_ACK_DISPLAYED,
    CE_ACK_FAILED
} ce_ack_result_t;

/** 当前命令。端口实现只读；由 poll 端口填写，其余字段由引擎推进 */
typedef struct {
    uint64_t generation;
    uint16_t count;   /* 该命令声明的 asset 数；>1 时本期只展示第一张 */
    uint16_t pad;
    char     command_id[CE_CMD_ID_MAX];
    char     type[CE_TYPE_MAX];
    char     asset_id[CE_ASSET_ID_MAX];
    char     url[CE_URL_MAX]; /* ticket 端口填入，download 端口使用 */
    uint32_t bytes;           /* download 端口回填实际字节数 */
    uint32_t ttl_s;           /* ticket 有效期，仅供日志与自检 */
    uint32_t render_revision; /* show 端口填写，匹配异步渲染回执 */
} cmd_exec_job_t;

/**
 * 端口。必须实现：poll / ticket / download / commit / show / ack。
 * 可选：cached（缺省视为未命中）、reserve（缺省不腾空间）、purge（缺省视为不支持）、
 *       emit（缺省不播报）。
 *
 * 端口运行在 app_photo 任务上下文，允许阻塞（HTTP / SD），但**禁止再建任务**。
 */
typedef struct {
    void *user;

    /** 拉一条待执行命令并**过滤掉不可解析的条目**（否则队头一条坏数据会堵死整队） */
    ce_result_t (*poll)(void *user, cmd_exec_job_t *out);
    /** 换 L1 短时效凭证；失败 FATAL 表示照片已不存在 */
    ce_result_t (*ticket)(void *user, const char *asset_id, const char *layer,
                          char *url, size_t cap, uint32_t *ttl_s);
    /** 下载到临时文件（可续传），回填已落盘字节数 */
    ce_result_t (*download)(void *user, const char *asset_id, const char *url, uint32_t *bytes);
    /** 校验长度并把临时文件转正、登记缓存索引 */
    ce_result_t (*commit)(void *user, const char *asset_id, uint32_t bytes);
    /** 请求展示；返回的 revision 用于关联显示层稍后发回的渲染结果 */
    ce_result_t (*show)(void *user, const char *asset_id, uint32_t *revision);
    /** 回 ack，显式携带是否实际完成了展示 */
    ce_result_t (*ack)(void *user, const char *command_id, uint64_t generation,
                       ce_ack_result_t result);

    /** 本地是否已有该图（命中则跳过下载三步） */
    bool        (*cached)(void *user, const char *asset_id);
    /** 下载前腾空间；FATAL 表示空间实在不够 */
    ce_result_t (*reserve)(void *user, uint32_t need_bytes);
    /** 清空本户缓存（purge_all） */
    ce_result_t (*purge)(void *user);
    /** 播报；实现方转成 app_event_post，不要在这里做重活 */
    void        (*emit)(void *user, ce_signal_t sig);
} cmd_exec_ports_t;

/** 预留下载空间：L1 800×480 JPEG 实测 150–300KB，留 512KB 余量给异常大图 */
#define CE_RESERVE_BYTES (512U * 1024U)

typedef struct {
    ce_state_t state;
    ce_state_t pad_state;
    uint32_t   poll_due_ms;
    uint32_t   poll_backoff_ms;
    uint32_t   last_poll_ms;
    uint32_t   job_started_ms;
    uint8_t    attempts;      /* 当前步骤已尝试次数 */
    uint8_t    commit_rounds; /* 已重下轮数 */
    ce_ack_result_t ack_result;
    char       last_result_command_id[CE_CMD_ID_MAX];
    ce_ack_result_t last_result;
    bool       kick_pending;
    /* 统计：遥测与联调只读，测试用来断言「没偷偷多拉一次」 */
    uint32_t   stat_polls;
    uint32_t   stat_commands;
    uint32_t   stat_acked;
    uint32_t   stat_failed;
    uint32_t   stat_offline;
    uint32_t   stat_retries;

    cmd_exec_job_t job;
    const cmd_exec_ports_t *ports;
} cmd_exec_t;

/** 初始化：立即允许第一次轮询（上电即拉，不等 10s） */
void cmd_exec_init(cmd_exec_t *ce, const cmd_exec_ports_t *ports);

/** 外部催一下（配对完成 / MQTT 通知）：下一个 tick 立即轮询 */
void cmd_exec_kick(cmd_exec_t *ce);

/**
 * 取下一个动作。
 * 返回非 WAIT 时必须调用对应端口，然后**必须**把结果交给 cmd_exec_result()；
 * 返回 WAIT 时按 *out_sleep_ms 睡（可被 app_task_notify 提前打断）。
 */
ce_action_t cmd_exec_next(cmd_exec_t *ce, uint32_t now_ms, uint32_t *out_sleep_ms);

/** 提交上一步端口调用的结果，推进状态机 */
void cmd_exec_result(cmd_exec_t *ce, uint32_t now_ms, ce_result_t result);
/** 提交渲染层的异步结果；revision 不匹配或状态不在等待时安全忽略。 */
void cmd_exec_render_result(cmd_exec_t *ce, uint32_t now_ms, uint32_t revision, bool success);

/** 当前命令（端口实现读 asset_id / url / bytes） */
const cmd_exec_job_t *cmd_exec_job(const cmd_exec_t *ce);

#ifdef __cplusplus
}
#endif
