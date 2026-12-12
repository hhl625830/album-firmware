/**
 * ota_sm.h — 升级编排：判定、分片下载状态机、开机确认（技术方案 §4.8 OTA）
 *
 * 为什么不是"直接调 esp_https_ota 就完了"：整条链路上有四件事一旦写错，
 * 用户看到的是「相框变砖」或「每天都弹升级却没一次成功」，而它们都不是网络问题：
 *
 *   1. **服务端忽略 Range 却回了 200**。我们已经在槽里写了 80%，若把这 200 的整份
 *      镜像追加在后面，sha256 要到下载完 1MB 之后才失败 —— 白费一次满速传输。
 *      正确处置是立刻 abort + begin 从头来。（offset 为 0 时 200 是合法的：我们本来
 *      就没带 Range，别把它当异常。）
 *   2. **摘要校验必须早于 `esp_ota_end`**。end 之后分区已被标成"可启动"，
 *      再发现字节不对就只能指望回滚，而回滚要用户重启一次才发生。
 *   3. **进度条不能倒退**。续传/重来会让 80% 掉回 3%，用户以为坏了，于是拔电。
 *   4. **开机确认的时机**。新镜像起来就立刻 mark_valid，等于把"Wi-Fi 起不来"这种
 *      固件永久钉在设备上；反过来"必须联网才确认"会让断网家庭每次升级都回滚。
 *      两个方向都要有兜底（见 ota_boot_verdict）。
 *
 * 本模块是**纯状态机 + 端口契约**：只决定下一步调哪个端口、拿到结果怎么走，
 * 不做一字节 IO、不读时钟、不分配。端口由 app_ota.c 用 esp_ota + http 实现，
 * 单测里换成假端口 + 假时钟，于是上述四类事故变成每次提交必现的用例。
 *
 * 线程约束：单线程驱动（只允许 ota 任务调用），内部无锁。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "ota_manifest.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ 策略参数 */

/** 分片大小：与 APP_NET_RESP_MAX 同量级，复用同一条 HTTP 通道。1.1MB 镜像约 18 片 */
#define OTA_CHUNK_BYTES          (64U * 1024U)
/** 单片连续失败上限（含首次）。Wi-Fi 抖动应当在 3 次内自愈 */
#define OTA_STEP_ATTEMPTS                3U
/** 一轮升级累计失败上限：超过就放弃到明天，避免每小时重下 1MB */
#define OTA_MAX_ATTEMPTS                 5U
/** 服务端反复忽略 Range 的重开上限。两次都是 200 说明对方根本不支持 Range */
#define OTA_MAX_RESTARTS                 2U
/** 整轮下载兜底时限。不是性能预算（1.1MB 在 1MB/s 下约 12s），是防"卡住不动" */
#define OTA_ROUND_DEADLINE_MS (15U * 60U * 1000U)
/** 失败退避：30s 起翻倍，30min 封顶 */
#define OTA_BACKOFF_MIN_MS    (30U * 1000U)
#define OTA_BACKOFF_MAX_MS    (30U * 60U * 1000U)
/** 常规检查周期：一天一次。与文档「每日一次 OTA 检查」一致 */
#define OTA_CHECK_INTERVAL_MS (24U * 60U * 60U * 1000U)
/** 让路重试：用户正在交互时推迟 5 分钟再看 */
#define OTA_DEFER_RETRY_MS    (5U * 60U * 1000U)

/* 开机确认窗口 */
/** 自检失败后留 30s 把话说完再回滚（屏上「升级失败」要能被看到） */
#define OTA_BOOT_GRACE_MS          (30U * 1000U)
/** 自检本身卡死也要回滚：永远 WAIT 等于把设备挂在新固件上不做决定 */
#define OTA_BOOT_SELFTEST_MAX_MS  (120U * 1000U)
/** 一直没网的兜底：断网家庭不能每次升级都被回滚，否则永远升不上去 */
#define OTA_BOOT_OFFLINE_MAX_MS    (10U * 60U * 1000U)

/* ------------------------------------------------------------ 判定 */

typedef enum {
    OTA_GO = 0,          /* 版本更新、容量够、现在不忙 → 开始下载 */
    OTA_SKIP_NOT_NEWER,  /* 清单版本不高于当前：既是不需要，也是防重放旧清单 */
    OTA_SKIP_TOO_LARGE,  /* 镜像超出槽容量：不可恢复，重试无意义 */
    OTA_DEFER_OFFLINE,   /* 没网 */
    OTA_DEFER_BUSY,      /* 用户正在交互：让路，一会儿再来 */
    OTA_DEFER_BACKOFF,   /* 上次失败还没到退避时间 */
    OTA_GIVE_UP          /* 连续失败次数用完 */
} ota_verdict_t;

typedef struct {
    uint32_t cur_version_code;
    uint32_t manifest_version_code;
    uint32_t manifest_size;
    uint32_t slot_bytes;     /* 0 = 未知，按 OTA_IMAGE_HARD_MAX 判 */
    bool     net_up;
    bool     busy;           /* 语音交互 / 命令执行在途 */
    uint8_t  attempt;        /* 本轮已失败次数 */
    uint32_t since_fail_ms;  /* 距上次失败；从未失败传 UINT32_MAX */
} ota_gate_in_t;

/**
 * 该不该升。
 *
 * 判定顺序是刻意的：先把"永远不该升"（版本不更新 / 太大）判掉，再判"现在不升"。
 * 反过来的话，配置错了的清单会在日志里表现成"一直在退避重试"，而真正的原因
 * （版本号写错、镜像超槽）永远看不见。
 *
 * `manifest_version_code <= cur` 一律拒绝，**相等也拒绝**：允许相等就等于允许
 * 重放一份旧签名清单把设备降级回有漏洞的版本，而设备侧没有别的字段能识别这件事。
 */
ota_verdict_t ota_gate(const ota_gate_in_t *in);

/** 失败退避：30s / 1min / 2min / … 封顶 30min。attempt 从 0 开始 */
uint32_t ota_backoff_ms(uint8_t attempt);

/**
 * 进度百分比，**单调不减**。
 *
 * 续传回退、Range 重开都会让 done 变小；屏上进度条倒退一次，用户就会去拔电源，
 * 而拔电源正好是这次升级最怕的事。prev 由调用方保存（首次传 0）。
 */
uint8_t ota_progress_pct(uint32_t done, uint32_t total, uint8_t prev);

/* ------------------------------------------------------------ 开机确认 */

typedef enum {
    OTA_SELFTEST_PENDING = 0, /* 还没结论（面板/SD/网络还在自检） */
    OTA_SELFTEST_OK,
    OTA_SELFTEST_FAIL
} ota_selftest_t;

typedef enum {
    OTA_BOOT_NONE = 0,   /* 不是待确认镜像，什么都不用做 */
    OTA_BOOT_WAIT,       /* 还没到能下结论的时候 */
    OTA_BOOT_MARK_VALID, /* 确认这一版，取消回滚 */
    OTA_BOOT_ROLLBACK    /* 主动重启回旧版（别带着坏固件继续跑） */
} ota_boot_action_t;

/**
 * 新镜像首次启动后该做什么。
 *
 * 双向兜底，缺一个都会出事：
 *   - 自检 FAIL → 30s 后主动重启回滚。不重启的话设备会带着"屏不亮/语音不工作"
 *     的固件一直跑，用户除了拔电没别的办法，而拔电才会触发回滚。
 *   - 自检 OK 但一直没联网 → 10min 后照样确认。否则用户家路由器坏了那天升级，
 *     会陷入"每次开机都回滚"的循环，永远升不上去。
 *   - 自检 PENDING 超过 120s → 按 FAIL 处理：卡住的自检本身就是一个缺陷。
 *
 * @param ever_online 本次启动后是否成功联网过（不是"当前是否在线"）
 */
ota_boot_action_t ota_boot_verdict(bool pending_verify, ota_selftest_t selftest,
                                   bool ever_online, uint32_t uptime_ms);

/* ------------------------------------------------------------ 状态机 */

typedef enum {
    OTA_SM_IDLE = 0,
    OTA_SM_MANIFEST,
    OTA_SM_BEGIN,
    OTA_SM_CHUNK,
    OTA_SM_WRITE,
    OTA_SM_DIGEST,
    OTA_SM_FINISH,
    OTA_SM_ABORT,
    OTA_SM_READY
} ota_sm_state_t;

typedef enum {
    OTA_ACT_WAIT = 0,   /* 按 *out_sleep_ms 睡 */
    OTA_ACT_MANIFEST,   /* 取清单 */
    OTA_ACT_BEGIN,      /* esp_ota_begin（会擦除目标槽） */
    OTA_ACT_CHUNK,      /* 取一片：offset = sm->written */
    OTA_ACT_WRITE,      /* 顺序写入 sm->chunk 里的那片 */
    OTA_ACT_DIGEST,     /* 结束摘要计算并取 hex */
    OTA_ACT_FINISH,     /* esp_ota_end + set_boot_partition */
    OTA_ACT_ABORT,      /* esp_ota_abort，失败收尾 */
    OTA_ACT_READY       /* 新镜像已就绪，可以重启 */
} ota_action_t;

typedef enum {
    OTA_RES_OK = 0,
    OTA_RES_NONE,    /* 服务端说"已是最新"（204/空体）：不是错误，不计数 */
    OTA_RES_RETRY,   /* 临时失败（断网/超时/5xx）：退避后重来 */
    OTA_RES_FATAL,   /* 不可恢复（404/403/镜像格式/分区不可写） */
    OTA_RES_RANGE    /* 我们带了 Range，对方却回 200/416：已写内容作废 */
} ota_result_t;

typedef enum {
    OTA_FAIL_NONE = 0,
    OTA_FAIL_MANIFEST_BAD,
    OTA_FAIL_NOT_NEWER,
    OTA_FAIL_TOO_LARGE,
    OTA_FAIL_NET,
    OTA_FAIL_RANGE,
    OTA_FAIL_OVERRUN,   /* 服务端给的字节多于清单声明 */
    OTA_FAIL_DIGEST,    /* sha256 不符 */
    OTA_FAIL_IMAGE,     /* esp_ota_end 不过 */
    OTA_FAIL_DEADLINE,
    OTA_FAIL_GAVE_UP
} ota_fail_t;

typedef enum {
    OTA_SIG_AVAILABLE = 0, /* value = version_code */
    OTA_SIG_PROGRESS,      /* value = 0~100 */
    OTA_SIG_FAILED,        /* value = ota_fail_t：**已经动过 flash**，要上屏 */
    OTA_SIG_READY,         /* 已就绪，即将重启 */
    /**
     * 后台检查阶段把重试次数用完（清单拉不到 / 服务端 5xx / 令牌失效）。
     *
     * 与 OTA_SIG_FAILED 分开是必须的：`OTA_FAIL_GAVE_UP` 描述的是**次数终点**，
     * 不是**阶段**。把它并进 FAILED 就会出现「设备一块完好、用户什么都没做，
     * 屏上却永久停在『升级失败』」—— 真机上已经踩到：开机时清单连续失败 5 次
     * （Wi-Fi 刚起、后端未就绪），屏上就是一块再也退不掉的故障页。
     * 这条信号只进日志，不上屏。
     */
    OTA_SIG_GAVE_UP
} ota_signal_t;

/** 一片数据的落点。端口填，状态机只读 */
typedef struct {
    const uint8_t *buf;
    uint32_t       len;
} ota_chunk_t;

/**
 * 端口。全部必实现（abort/emit 允许为空，缺省视为无操作）。
 * 运行在 ota 任务上下文，允许阻塞（HTTP / flash 擦写），禁止再建任务。
 */
typedef struct {
    void *user;

    /** 取清单。服务端"已是最新"回 204/空体 → 端口返回 FATAL 之外的 NOT_FOUND 语义 */
    ota_result_t (*manifest)(void *user, ota_manifest_t *out);
    /** 打开目标槽（擦除）。返回前必须重置摘要上下文 */
    ota_result_t (*begin)(void *user);
    /** 取一片到 *out。offset 为 0 时**不要**带 Range 头；返回 OK 时 out->len>0 */
    ota_result_t (*chunk)(void *user, uint32_t offset, uint32_t want, ota_chunk_t *out);
    /** 顺序追加并更新摘要。返回 OK 表示 this 片已全部落盘 */
    ota_result_t (*write)(void *user, const uint8_t *buf, uint32_t len);
    /** 结束摘要，写 64 位小写 hex + NUL */
    ota_result_t (*digest)(void *user, char out_hex[OTA_SHA256_HEX + 1]);
    /** esp_ota_end 校验镜像 + esp_ota_set_boot_partition */
    ota_result_t (*finish)(void *user);
    void         (*abort)(void *user);
    void         (*emit)(void *user, ota_signal_t sig, uint32_t value);
} ota_ports_t;

typedef struct {
    ota_sm_state_t state;
    ota_sm_state_t after_abort; /* ABORT 之后回到哪儿 */
    uint8_t        pct;         /* 进度高水位 */
    uint8_t        step_attempts;
    uint8_t        fail_count;
    uint8_t        restarts;
    bool           net_up;
    bool           busy;
    uint32_t       cur_version_code;
    uint32_t       slot_bytes;  /* 0 = 未知 */
    uint32_t       written;
    uint32_t       next_check_ms;
    uint32_t       round_start_ms;
    uint32_t       last_fail_ms;
    ota_fail_t     fail;
    ota_manifest_t m;
    ota_chunk_t    chunk;
    /** digest 端口写这里（64 位小写 hex + NUL），比对在状态机里做 */
    char           digest_hex[OTA_SHA256_HEX + 1];
    /* 统计：遥测与联调只读，测试用来断言"没偷偷多取一片" */
    uint32_t       stat_checks;
    uint32_t       stat_chunks;
    uint32_t       stat_bytes;
    const ota_ports_t *ports;
} ota_sm_t;

/** 初始化：立即允许第一次检查（上电即查，不等 24h） */
void ota_sm_init(ota_sm_t *sm, const ota_ports_t *ports);

/** 环境变化（联网/交互状态/当前版本/槽容量）：每个 tick 前刷新 */
void ota_sm_set_env(ota_sm_t *sm, bool net_up, bool busy);

/** 外部催一下（EV_NET_UP / 用户点了"立即检查"） */
void ota_sm_kick(ota_sm_t *sm, uint32_t now_ms);

/**
 * 取下一个动作。返回非 WAIT 时必须调对应端口，然后**必须**把结果交给 ota_sm_result()。
 */
ota_action_t ota_sm_next(ota_sm_t *sm, uint32_t now_ms, uint32_t *out_sleep_ms);

/** 提交上一步端口调用的结果 */
void ota_sm_result(ota_sm_t *sm, uint32_t now_ms, ota_result_t res);

#ifdef __cplusplus
}
#endif
