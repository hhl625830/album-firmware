/**
 * http_slot.h — HTTP 连接槽位与复用判据（纯逻辑，host 可测）
 *
 * 背景：esp_http_client 的 handle 可以复用 TLS 连接，但**不能在多个任务间共享**。
 * 本工程里 net(voice) / photo / ota / pair 是优先级不同的四个任务，若共用一把
 * client + mutex，prio2 的 ota 持锁下载会直接卡住 prio19 的 voice —— 这是
 * 实时性门禁要拦的优先级反转。所以按任务句柄分槽，一任务一连接。
 *
 * 这里只放判据：选哪个槽、要不要重开、URL 的 authority 是什么、服务端是否
 * 说了 Connection: close。真正的 esp_http_client_* 调用留在 app_net.c。
 * 全部函数只用 libc，host 单测直接编。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 6 个槽覆盖 net / voice / photo / ota / pair / console；槽满降级为一次性 client，
 * 功能不退化，只是没有省掉 TLS 握手。 */
#define HTTP_SLOT_MAX 6U

typedef enum {
    HTTP_SLOT_FRESH = 0,  /* 槽已分到但还没有 client：init */
    HTTP_SLOT_REUSE,      /* client 有效、链路与 host 未变：只复位逐请求状态 */
    HTTP_SLOT_REOPEN,     /* client 有效但 Wi-Fi 重连或 host 变了：close() 打回 INIT 再 open */
    HTTP_SLOT_EPHEMERAL   /* 槽满：init/use/cleanup，本请求独占 */
} http_slot_action_t;

typedef struct {
    const void *owner;                              /* 当前任务句柄 */
    const void *slot_owner[HTTP_SLOT_MAX];          /* 每槽的占用者；NULL = 空闲 */
    const char *slot_host[HTTP_SLOT_MAX];           /* 该槽 client 当前连的 authority */
    uint32_t    slot_epoch[HTTP_SLOT_MAX];          /* 建连时的链路代际 */
    bool        slot_has_client[HTTP_SLOT_MAX];
    uint32_t    link_epoch;                         /* 当前链路代际 */
    const char *req_host;                           /* 本次请求的 authority */
} http_slot_view_t;

typedef struct {
    int                index;  /* 0..HTTP_SLOT_MAX-1；-1 = 用临时 client */
    http_slot_action_t action;
} http_slot_plan_t;

/**
 * 选槽 + 决定动作。同任务重入时返回它自己的槽（esp_http_client 在 rotate_token
 * 的递归里是串行的，内层先结束，外层才建连，不会双重占用）。
 * 输入是快照，不修改 in；纯函数。
 */
void http_slot_plan(const http_slot_view_t *in, http_slot_plan_t *out);

/** 链路代际 +1；0 保留给「未初始化」，不会被产生。 */
uint32_t http_slot_next_epoch(uint32_t epoch);

/**
 * 取绝对 URL 的 authority（host[:port]），忽略 path/query/fragment。
 * 只有 authority 变化才需要换连接；query 变了（预签名 URL）不该反复握手。
 */
bool http_url_authority(const char *url, char *out, size_t cap);

/** 响应头是否为 `Connection: close`（token 级匹配，closer 不算）。 */
bool http_header_is_connection_close(const char *key, const char *value);

/**
 * 复用 handle 时必须逐请求删掉的可变请求头。
 * esp_http_client_prepare() 只清响应状态、不清请求头；漏删就会把上一条的
 * Authorization / Range 带到下一条。
 */
const char *const *http_slot_volatile_headers(size_t *count);

#ifdef __cplusplus
}
#endif
