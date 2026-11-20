/**
 * cache_index.h — 本地照片缓存索引与淘汰决策（技术方案 §4.5 / §4.6）
 *
 * 只做决策，不碰 SD：谁该留、谁该删、删几个才够，全部在这里算清楚，
 * app_storage 只负责按结果执行文件操作。这样「淘汰策略」可以在 host 上被穷举测试，
 * 而不必插卡、不必等空间真的满。
 *
 * 三条不可违反的规则：
 *   1. **当前正在展示的照片永不淘汰**（pinned）—— 否则会出现「屏幕上的图突然消失」；
 *   2. 淘汰按最久未用（LRU）顺序，且**不按大小贪心**：贪心会让大图活下来、小图反复重下；
 *   3. **索引说「有」的时候文件必须真的在**：因此登记只发生在 rename 成功之后，
 *      删除只发生在 unlink 之后（顺序反了就会留下索引与磁盘不一致的幽灵条目）。
 *
 * ## 为什么要支持「外部槽位」（attach）
 *
 * 设备缓存预算 2000 张（技术方案 §4.6），一条索引 64 字节，2000 条 = 128KB。
 * 这块**不能放 BSS**：S31 内部 SRAM 只有几百 KB，128KB 会直接挤掉 LVGL 的绘制缓冲
 * 和 TLS 的握手缓冲。所以槽位由 `app_storage` 在挂载时从 PSRAM 一次性取，再 `attach` 进来；
 * host 单测给一个静态小数组即可。运行期**永不重新分配**，容量一次定死。
 *
 * ## 时间键（used_at）
 *
 * `used_at` 只用于排序，不表示真实时间，两个来源共处同一空间：
 *   - 启动扫描：文件 mtime（epoch 秒），于是「上次开机前谁更久没用」被保留下来；
 *   - 运行期：内部自增序号，`admit_at()` 会把它抬到 max(序号, used_at) 之上，
 *     保证新落的图永远比扫描出来的旧图「更新」。
 * 这样掉电重启后 LRU 顺序不丢，也不需要 RTC 已经校时（FAT 的 1980 年时间戳照样单调）。
 *
 * 本文件不依赖任何 ESP-IDF / FreeRTOS 头文件，host 可单测（infra/ci/check_fw_host.sh）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CACHE_ID_MAX      40U   /* asset_id 为 uuid 36 + NUL */
#define APP_CACHE_SLOTS_MIN    8U
#define APP_CACHE_SLOTS_MAX 2048U   /* 2000 张预算 + 余量 */

/** 一条索引（公开是因为槽位由调用方分配，形状即契约） */
typedef struct {
    char     asset_id[APP_CACHE_ID_MAX];
    uint32_t bytes;
    uint64_t used_at;  /* 排序键，见文件头 */
    bool     used;
    bool     pinned;
} cache_index_entry_t;

/**
 * 绑定槽位并清空。slots 必须长期有效（PSRAM / 静态数组），cap 即最终容量。
 * 未 attach 时所有接口返回 APP_ERR_INVALID_STATE —— 静默当作「缓存为空」会让
 * 每条命令都重下一遍，且没人知道为什么。
 */
app_err_t cache_index_attach(cache_index_entry_t *slots, size_t cap);

/** 当前容量（未 attach 返回 0） */
size_t cache_index_capacity(void);

/** 清空（保留已绑定的槽位）：purge_all / 换户之后调用 */
void cache_index_reset(void);

/** 找下标，未命中返回 -1 */
int cache_index_find(const char *asset_id);

/** 已登记条目的字节数；未登记返回 0 */
uint32_t cache_index_size(const char *asset_id);

/**
 * 登记一张已确认落盘的照片，`used_at` 由调用方给（扫描用 mtime）。
 * 已存在时只刷新使用时间与字节数（幂等）。索引满返回 APP_ERR_NO_SPACE ——
 * 调用方先 evict，再 admit，不要在这里偷偷淘汰。
 */
app_err_t cache_index_admit_at(const char *asset_id, uint32_t bytes, uint64_t used_at);

/** 同 admit_at，时间键取内部自增序号（运行期新落盘的图） */
app_err_t cache_index_admit(const char *asset_id, uint32_t bytes);

/** 命中则刷新使用时间并置 *hit = true；未命中 *hit = false（不算错误） */
app_err_t cache_index_touch(const char *asset_id, bool *hit);

/** 同 touch，时间键由调用方给 */
app_err_t cache_index_touch_at(const char *asset_id, uint64_t used_at, bool *hit);

/** 钉住/解钉当前展示的照片 */
app_err_t cache_index_pin(const char *asset_id, bool pinned);

/** 全部解钉（换户后上一户的展示图不再受保护） */
void cache_index_clear_pins(void);

app_err_t cache_index_drop(const char *asset_id);

size_t   cache_index_count(void);
uint32_t cache_index_bytes(void);
uint32_t cache_index_pinned_bytes(void);

/** 最久未用的可淘汰条目下标（全 pinned 或空表返回 -1），用于「槽位满时换掉最旧的」 */
int cache_index_oldest_unpinned(uint64_t *out_used_at);

/**
 * 生成淘汰计划：按 LRU 顺序挑出 unpinned 条目，直到**同时**满足
 *   累计字节 ≥ need_bytes 且 条数 ≥ need_items。
 * ids 由调用方提供（形状 char (*ids)[APP_CACHE_ID_MAX]），最多写 max_ids 条。
 *
 * 返回淘汰条数；可淘汰的总量不够时返回 `APP_ERR_NO_SPACE`（调用方应清全表或拒绝下载）。
 * 为什么不是 -1：-1 与 `APP_ERR_INVALID_ARG` 撞值，调用方分不清「参数错」和「清完也不够」。
 * 本函数**不改状态**：计划与执行分离，便于先 unlink 再 drop，
 * 避免中途失败后索引说「有」而文件已无。
 */
int cache_index_evict_plan(uint32_t need_bytes, uint32_t need_items,
                           char (*ids)[APP_CACHE_ID_MAX], size_t max_ids);

#ifdef __cplusplus
}
#endif
