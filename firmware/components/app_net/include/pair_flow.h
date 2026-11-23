/**
 * pair_flow.h — 设备配对流程（纯逻辑，无 I/O、无 IDF 依赖）
 *
 * 配对是相框的 day-0 动作：没有 device_id / device_secret，后面所有接口都调不通。
 * 而它发生在最糟糕的时刻 —— 用户刚拆箱、Wi-Fi 信号未知、人可能已经走开。
 * 所以这里把「能不能发、发什么、失败算什么」全部钉成可单测的规则，UI 只负责画格子。
 *
 * 三条不可动摇的规则：
 *
 * 1. **非数字字符不产生任何状态变化**。触摸屏误触、遥控器按键都会送进意料之外的字符，
 *    静默丢弃比弹提示更不容易让老人困惑。
 *
 * 2. **网络失败不清输入、不计数**。服务端可能已经消费了配对码只是响应丢了 ——
 *    此时清空输入等于让用户回手机重新生成一个码（一个动作变成两个流程）。
 *    后端对「同码 + 同 SN」做了幂等重放，所以保留输入直接重试是安全的。
 *    反过来，服务端明确说「码不对 / 已用 / 过期」时必须清空：那个码再按一百次也不会成功。
 *
 * 3. **网络抖动不该把人锁在门外**。只有服务端明确拒绝才计入连续失败；
 *    连续 5 次才锁 60s。锁的是「猜码」，不是「网差」。
 *
 * 本文件只用 libc + `app_json`（后者同样无 IDF 依赖），因此 host 可直接 cc 编译并
 * 单测，包括拿真实后端响应字节跑 claim 的分类（infra/ci/check_fw_host.sh）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PAIR_CODE_LEN           6U
#define PAIR_FAILS_TO_LOCK      5U      /* 连续被服务端拒绝 5 次才锁 */
#define PAIR_LOCK_MS            60000U  /* 锁 60s：够挡住猜码，又不至于让人放弃 */
#define PAIR_IDLE_CLEAR_MS      60000U  /* 输入后 60s 无动作即清空，别把半截码留在屏幕上 */
#define PAIR_CLAIM_TIMEOUT_MS   15000U  /* 在途超过 15s 当网络失败处理，否则界面永久"正在配对" */

typedef enum {
    PAIR_STATE_IDLE = 0,  /* 无输入 */
    PAIR_STATE_TYPING,    /* 已输入 1~5 位 */
    PAIR_STATE_READY,     /* 已输满 6 位，可提交 */
    PAIR_STATE_CLAIMING,  /* 请求在途 */
    PAIR_STATE_BOUND,     /* 配对成功，已有凭据 */
    PAIR_STATE_LOCKED,    /* 冷却中 */
} pair_state_t;

typedef enum {
    PAIR_RESULT_OK = 0,
    PAIR_RESULT_CODE_NOT_FOUND, /* 404 CLAIM_CODE_NOT_FOUND */
    PAIR_RESULT_CODE_USED,      /* 409 CLAIM_CODE_USED（被别的 SN 用过） */
    PAIR_RESULT_CODE_EXPIRED,   /* 409 CLAIM_CODE_EXPIRED */
    PAIR_RESULT_RATE_LIMITED,   /* 429 */
    PAIR_RESULT_NET,            /* 传输失败 / 超时 / 5xx：可原样重试 */
    PAIR_RESULT_MALFORMED,      /* 200 但缺 device_secret：服务端契约违约，重试无意义 */
    PAIR_RESULT_MAX
} pair_result_t;

typedef enum {
    PAIR_SUBMIT_OK = 0,   /* 可以发 */
    PAIR_SUBMIT_INCOMPLETE,
    PAIR_SUBMIT_BUSY,     /* 上一次还在途 */
    PAIR_SUBMIT_LOCKED,
    PAIR_SUBMIT_BOUND,    /* 已绑定，不必再配 */
} pair_submit_t;

typedef struct {
    uint8_t      state;         /* pair_state_t */
    uint8_t      len;           /* 已输入位数 0~6 */
    uint8_t      fails;         /* 服务端明确拒绝的连续次数 */
    uint8_t      last_result;   /* pair_result_t；0 = 无 */
    uint32_t     lock_until_ms;
    uint32_t     last_input_ms; /* 最近一次按键时刻 */
    uint32_t     claiming_ms;   /* 提交时刻，用于在途超时 */
    char         code[PAIR_CODE_LEN + 1];
} pair_flow_t;

void pair_flow_init(pair_flow_t *f);

/**
 * 追加一位数字。非 '0'~'9' 一律忽略。
 * 返回 true 表示"刚好输满，应立即提交"（省掉一次确认按键：老人不会想按第二步）。
 */
bool pair_flow_digit(pair_flow_t *f, char ch, uint32_t now_ms);

bool pair_flow_backspace(pair_flow_t *f, uint32_t now_ms);
/** 清空输入但不动失败计数与锁定（用户主动重输） */
void pair_flow_clear(pair_flow_t *f);

/**
 * 一次性写入整串 6 位码（BLE 配网通道）。
 *
 * 为什么不复用 pair_flow_digit 逐位喂：按键通道是**单槽**的（on_key 只存最后一次按键），
 * 从蓝牙连发 6 个事件必然丢位。整串写入把「6 位码」当成一个原子输入，
 * 与触屏"一位一位按"得到的状态完全一致（READY）。
 *
 * 合法性口径与 digit 相同：非数字一律拒绝整串（不猜、不修正）。
 * 在途 / 已绑定 / 冷却期拒绝：那时屏幕上的码已经不是"正在编辑"的码了。
 */
bool pair_flow_set_code(pair_flow_t *f, const char *code, uint32_t now_ms);

/** 输满才返回码，否则 NULL */
const char *pair_flow_code(const pair_flow_t *f);

/** 提交闸门；不允许时 *out_wait_ms 给出建议等待时长（0 表示不必等） */
pair_submit_t pair_flow_can_submit(const pair_flow_t *f, uint32_t now_ms, uint32_t *out_wait_ms);

void pair_flow_mark_claiming(pair_flow_t *f, uint32_t now_ms);

void pair_flow_on_result(pair_flow_t *f, pair_result_t r, uint32_t now_ms);

/**
 * 时间驱动：锁定到期 / 在途超时 / 空闲清空。
 * 返回 true 表示状态变了，屏幕需要重画。
 */
bool pair_flow_tick(pair_flow_t *f, uint32_t now_ms);

/** 给屏幕的一行提示（屏幕是唯一强制载体，文案由这里统一出口） */
const char *pair_flow_hint(const pair_flow_t *f);

/** 现在是否接受按键（在途 / 已绑定 / 锁定中一律不接受），用于键盘置灰 */
bool pair_flow_can_edit(const pair_flow_t *f, uint32_t now_ms);

/** 已输入位数（屏幕画 6 个格子） */
uint8_t pair_flow_entered(const pair_flow_t *f);

/**
 * 把 claim 响应分类（纯逻辑）。
 *
 * 单独抽出来是为了能拿**真实后端响应字节**验证分类规则：这里错一个分支，
 * 用户看到的可能是"配对码不对"（其实码没错，是网络 500），进而把好不容易生成
 * 的码扔掉。status < 0 表示传输层没拿到响应。
 *
 * 成功时把 device_id / device_secret 拷到调用方缓冲；字段缺失或超长一律
 * PAIR_RESULT_MALFORMED（200 却不给凭据 = 契约违约，不是网络问题）。
 */
pair_result_t pair_parse_claim(int status, const char *json, size_t len,
                               char *out_device_id, size_t id_cap,
                               char *out_secret, size_t secret_cap);

#ifdef __cplusplus
}
#endif
