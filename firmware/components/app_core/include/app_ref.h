/**
 * app_ref.h — 引用计数句柄池（技术方案 §4.2.4 通道二）
 *
 * 为什么需要它：事件体固定 ≤32 字节，装不下 ASR 文本和检索结果；而这两类事件
 * **丢一条就等于「用户说了话，相框永远在想」**，不能用「队列满即丢」的语义。
 * 所以数据面走独立句柄队列（8 深）＋ 固定槽池（4 槽 × 8KB，开机一次性从 PSRAM 取），
 * 运行期零分配、零碎片。
 *
 * 生命周期：alloc(引用=1) → 写入 → commit → post_ref（所有权移交事件队列）
 *           → 分发结束由总线 release → 归零回池。
 * 订阅者若需跨回调持有，必须自行 app_ref_acquire()。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_REF_SLOTS       4U
#define APP_REF_SLOT_BYTES  (8U * 1024U)

typedef struct app_ref app_ref_t;

/** 开机一次性从 PSRAM 切 4 槽；失败即降级为「只支持值事件」，不阻断启动 */
app_err_t app_ref_pool_init(void);

/** 取一个空槽，引用计数置 1；无空槽返回 APP_ERR_BUSY（调用方应回退为值事件或拒绝本轮） */
app_err_t app_ref_alloc(size_t cap, app_ref_t **out);

uint8_t *app_ref_data(app_ref_t *h);
size_t   app_ref_cap(const app_ref_t *h);

/** 定长提交：之后只读，used 参与长度校验，禁止超出 cap */
app_err_t app_ref_commit(app_ref_t *h, size_t used);
size_t    app_ref_len(const app_ref_t *h);

/** 加一，返回同一句柄；已归零则返回 NULL */
app_ref_t *app_ref_acquire(app_ref_t *h);

/** 减一，归零时回池。传 NULL 安全 */
void app_ref_release(app_ref_t *h);

uint8_t app_ref_used_slots(void);
uint32_t app_ref_alloc_fail_count(void);

#ifdef __cplusplus
}
#endif
