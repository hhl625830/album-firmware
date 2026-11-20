/**
 * net_retry.h — 重试与退避策略（技术方案 §4.5 网络韧性）
 *
 * 两件事分开写：**该不该重试**（状态码语义）与**隔多久重试**（退避曲线）。
 * 混在一起是常见错误：401 退避十次也只是把过期令牌重放十次。
 *
 * 判据表（与后端 e2e 的实测状态码一一对应）：
 *   200/201/202/204 → NET_ACT_OK
 *   401/403         → NET_ACT_AUTH  换令牌后**只重试一次**；再失败即放弃（防死循环刷接口）
 *   404             → NET_ACT_FAIL  资源/设备不存在，重试无意义（解绑、资产已删）
 *   408/425/429/5xx → NET_ACT_RETRY
 *   其余 4xx        → NET_ACT_FAIL  客户端错误，重试不改结果
 *
 * 本文件不依赖任何 ESP-IDF / FreeRTOS 头文件，host 可单测（infra/ci/check_fw_host.sh）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NET_ACT_OK = 0,
    NET_ACT_RETRY, /* 等一会儿再来 */
    NET_ACT_AUTH,  /* 换设备令牌后重来一次 */
    NET_ACT_FAIL   /* 放弃，向上报错 */
} net_action_t;

net_action_t net_classify_status(int http_status);

/* ---------------------------------------------------------------------------
 * 指数退避 + ±20% 抖动
 *
 * 抖动的目的不是好看：一个小区几十台相框同时掉线，无抖动会在同一毫秒集体重连，
 * 把家宽和云端一起打垮。
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t base_ms; /* 首次退避（建议 500） */
    uint32_t cap_ms;  /* 上限（建议 30000） */
    uint32_t rnd;     /* 抖动种子；设备侧用 esp_random() 初始化，测试用固定值 */
    uint8_t  n;       /* 已连续失败次数 */
} net_backoff_t;

#define NET_BACKOFF_MAX_SHIFT 10U /* 2^10 倍后必然到 cap，避免移位溢出 */

void     net_backoff_init(net_backoff_t *b, uint32_t base_ms, uint32_t cap_ms, uint32_t seed);

/** 返回本次应等待的毫秒数，并把失败计数 +1（下次更久） */
uint32_t net_backoff_next_ms(net_backoff_t *b);

/** 无抖动的名义间隔，便于日志与测试对账 */
uint32_t net_backoff_nominal_ms(const net_backoff_t *b);

/** 成功一次即清零：网络恢复后不该还带着半小时的退避 */
void net_backoff_on_success(net_backoff_t *b);

uint8_t net_backoff_attempts(const net_backoff_t *b);

#ifdef __cplusplus
}
#endif
