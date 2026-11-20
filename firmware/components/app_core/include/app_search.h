/**
 * app_search.h — 检索结果（候选列表）的跨域契约（技术方案 §4.2.4 / §5.1）
 *
 * `EV_SEARCH_RESULT` 走数据面 8KB 句柄槽，但槽里装什么此前没有定义：
 * ui_model 收到事件只切了场景，候选列表无人解析。于是产品要求的
 * 「RESULT（1/5/9 张，可翻页点选）」在固件侧是空的。
 *
 * 载荷格式（定长，无分隔符、无变长字段）：
 *
 *   offset 0            : uint8  count          —— 候选张数 0..APP_SEARCH_MAX
 *   offset 1 + 36*i     : char   uuid[36]       —— 第 i 张的 asset_id，小写或大写 hex
 *
 * 为什么定长无分隔符：解析器吃的是云端返回的字节，属于不可信输入。
 * 定长格式下「第 i 项在哪儿」是算术而不是扫描，越界只可能来自 count 本身，
 * 校验一处即可封死（扫描式解析要同时防漏分隔符与超长项）。
 *
 * 为什么拒绝而不是跳过非法项：候选列表是「用户将要看到并点选的东西」，
 * 静默丢掉一项会让设备上显示的张数和云端不一致，用户点第 3 张却得到第 4 张。
 * 宁可整条结果作废（退化成 SCENE_EMPTY 文案），也不给错位的列表。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 产品上限 9（1/5/9 三档），也是 8KB 槽在定长格式下最宽松的合理取值 */
#define APP_SEARCH_MAX 9

/** asset_id 固定 36 字符 uuid（与缓存文件名同一规则），不带 NUL */
#define APP_SEARCH_ID_LEN 36
#define APP_SEARCH_ID_MAX (APP_SEARCH_ID_LEN + 1)

/** 解析所需的最小字节数（count 字节 + count 个定长 id） */
#define APP_SEARCH_BYTES(n) (1U + (size_t)(n) * APP_SEARCH_ID_LEN)

/*
 * ---- v1.1 追加：载荷尾部的可选 1 字节 flags ----
 *
 * 位置固定在 `APP_SEARCH_BYTES(count)`（即最后一个 id 之后），**不前置**：
 * 前置会让老固件把 flags 当成 count 读，把 1 当成「1 张候选」——
 * 尾部追加则是老固件"忽略尾部多余字节"，行为不变。这是头文件里那句
 * 「len 大于所需时接受并忽略尾部」当初就留好的缝。
 */
#define APP_SEARCH_FLAG_DEGRADED 0x01U

/** flags 字节在载荷里的下标（给定 count 时）。解析与生产必须用同一算式 */
#define APP_SEARCH_FLAGS_OFF(n) APP_SEARCH_BYTES(n)

typedef struct {
    uint8_t count;
    /**
     * `APP_SEARCH_FLAG_*` 位掩码。老载荷（无尾部 flags 字节）解析为 0。
     *
     * 为什么 degraded 走 flags 而不是单独一条事件：值事件队列与句柄事件队列
     * 之间**没有顺序契约**，拆成两条会出现「角标先到、结果后到」的错位，
     * 用户看到「结果可能不准」却看不到任何结果。
     */
    uint8_t flags;
    /** 每项以 NUL 结尾，便于直接当 C 字符串用；count 之外的槽清零 */
    char    asset_id[APP_SEARCH_MAX][APP_SEARCH_ID_MAX];
} app_search_result_t;

/**
 * 把事件槽里的裸字节解析成候选列表。
 *
 * 拒绝条件（任一命中即整条作废）：
 *   - buf/out 为空、len 连 count 字节都没有
 *   - count > APP_SEARCH_MAX
 *   - len < 1 + 36 * count（被截断）
 *   - 任一 id 含 uuid 白名单外字符，或全为 '0'（明显是零值/占位）
 *   - 出现重复 id（同一次检索返回两张同一资产，点选语义就说不清了）
 *
 * len 大于所需时**接受**并忽略尾部：将来在尾部追加字段（如分数、分页提示）
 * 时，老固件不必立刻拒绝新载荷。
 */
app_err_t app_search_parse(const uint8_t *buf, size_t len, app_search_result_t *out);

/** 该 id 是否是合法的 36 字符 uuid（只允许 hex 与 '-'，且不全为 '0'） */
bool app_search_id_valid(const char *id);

/**
 * 只读载荷尾部的 flags 字节（不解析候选表）。
 *
 * 给 ui_model 用：它拿到的是句柄槽里的裸字节，只需要知道「这次是不是降级结果」，
 * 不应该为了 1 个 bit 去复制一份 `app_search_result_t`（那张表 1+1+9×37 ≈ 335B，
 * 在 4KB 栈的分发任务里是一次可避免的拷贝）。
 *
 * 任何不合法（NULL / len 不足 / count 越界 / 尾部没有 flags 字节）一律返回 false：
 * 「读不出降级位」等价于「不降级」，这是唯一安全的默认值 —— 反过来会在正常结果上
 * 常亮一个「结果可能不准」的角标，用户会以为设备一直有问题。
 */
bool app_search_is_degraded(const uint8_t *buf, size_t len);

/*
 * 生产者三件套（实现在 app_search_pub.c，依赖事件总线与句柄池）。
 *
 * 为什么单独一个文件：`app_search.c` 是纯逻辑，host 单测只链它和 libc。
 * 把 post 也写进去，那支单测就得拖进 FreeRTOS 与句柄池，等于把「可离线断言」
 * 变成「只能上板看」。
 *
 * 为什么不是三个域各发一次：检索结果同时决定候选表（app_cand）、场景（ui_model）
 * 和预取（app_photo）。三处各拼一次载荷，迟早在「count 与数组长度谁为准」
 * 上给出不同答案。**发事件只有这一条路。**
 */

/** 广播「开始检索」（清候选、切 THINKING） */
app_err_t app_search_publish_start(void);

/**
 * 广播候选列表（数据面句柄事件，8KB 槽）。
 * count 为 0 或超限返回 APP_ERR_INVALID_ARG；句柄池满返回 APP_ERR_BUSY。
 * **失败时不会自动退化成「没找到」**：那是两种完全不同的用户可见结论，
 * 由调用方显式选择（通常重试一次，仍失败再按 FAIL 处理）。
 */
app_err_t app_search_publish_result(const app_search_result_t *r);

/** 广播「没找到」 */
app_err_t app_search_publish_not_found(void);

#ifdef __cplusplus
}
#endif
