/**
 * app_storage.h — SD 卡挂载与本地图片缓存（开发文档 §1.2）
 *
 * 写入一律两阶段：cache_put_part() 落分片 → cache_commit() 校验长度后原子 rename，
 * 未 commit 的分片由下一次 storage_mount() 的启动扫描清理，不产生半张图。
 *
 * 本组件是**缓存的唯一主人**：索引（cache_index）、文件布局（cache_fs）、淘汰执行都在这里。
 * 其它域只允许读索引与钉住当前展示（cache_index_find / cache_index_pin），
 * 不直接碰文件 —— 一旦有两处代码往同一张图上写，掉电后的状态就没人能解释清楚。
 *
 * 挂载失败（无卡 / 卡坏）不是致命错误：整机降级为「只能看云端失败提示」，
 * 命令执行机按临时失败处理（不 ack），换卡重启后同一张照片还能回来。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CACHE_LAYER_L0 "L0" /* ≥1024px，仅供云端索引与手机侧回看 */
#define APP_CACHE_LAYER_L1 "L1" /* 800x480，设备展示层 */
#define APP_CACHE_LAYER_L2 "L2" /* 320x192，列表缩略 */

/* 双阈值（技术方案 §4.6）：只按张数管不住 SD 实际占用（2000×300KB≈600MB，随手机拍照变化） */
#define APP_CACHE_BUDGET_ITEMS 2000U
#define APP_CACHE_BUDGET_BYTES (1024U * 1024U * 1024U)

/**
 * 挂载 SD 并重建缓存索引（BSP `fs_sdcard` 设备；启动扫描会清 `.part` 残留）。
 * 幂等：已挂载直接返回 APP_OK；失败可再次调用重试。
 */
app_err_t storage_mount(void);
bool      storage_is_mounted(void);

app_err_t cache_put_part(const char *asset_id, const char *layer,
                         uint32_t offset, const void *data, size_t len);

/** 已落盘的分片字节数；没有分片返回 APP_ERR_NOT_CACHED。用于断点续传的 Range 起点 */
app_err_t cache_part_size(const char *asset_id, const char *layer, uint32_t *out_bytes);

/**
 * 转正：长度校验 + 原子 rename + 登记索引（L1）。
 *
 * 为什么没有 sha256 参数：L1 是预签名直下，服务端根本不给摘要，传个 NULL 进来只是
 * 一个「看起来在校验」的假象。完整性由 HTTPS + Content-Length 保证，
 * 落盘这层做的是**长度一致性**校验。真需要摘要的是 OTA 包，那里自己校验，不走这里。
 */
app_err_t cache_commit(const char *asset_id, const char *layer, size_t total_bytes);

/** 已 commit 的整张图读进调用方缓冲区；缓冲不够时 *out_len 回填真实大小（APP_ERR_NO_SPACE） */
app_err_t cache_load(const char *asset_id, const char *layer,
                     void *buf, size_t cap, size_t *out_len);

/** 已 commit 文件的绝对路径（展示层按路径交给解码器，避免再拷一份 300KB） */
app_err_t cache_path(const char *asset_id, const char *layer, char *out, size_t cap);

/**
 * 某一层的正式文件是否已在盘上。
 *
 * 与 cache_path 的区别：后者**只拼路径**，文件不存在也返回 APP_OK。
 * 想知道「要不要下载」必须用这个，否则会出现「以为有、跳过下载，读的时候是
 * NOT_CACHED」—— 而那条路径上不会有任何失败日志。
 */
app_err_t cache_has(const char *asset_id, const char *layer, bool *out);

/**
 * 删掉某一张的某一层（含半成品分片）。
 *
 * 只对**不进索引的层**（L2）开放：缩略图没有 LRU 条目，容量不由索引约束，
 * 写它的人必须负责清它。L1 请走淘汰链路（cache_lru_evict / cache_purge_household），
 * 从这里删会留下「索引说有、文件已删」的幽灵条目。传 L1 返回 APP_ERR_INVALID_ARG。
 */
app_err_t cache_discard(const char *asset_id, const char *layer);

/** 为即将落盘的一张图腾空间（字节 + 名额）；腾不出来返回 APP_ERR_NO_SPACE */
app_err_t cache_lru_evict(size_t need_bytes, size_t *freed_bytes);

/** 对应云端 purge_all 命令：清空本户缓存并回报 purge_receipt 摘要 */
app_err_t cache_purge_household(void);

app_err_t cache_stats(uint16_t *count, uint32_t *bytes, uint32_t *free_bytes);

/* ---------------------------------------------------------------------------
 * 浏览缓存照片（主界面左右滑动）需要的只读索引快照 —— 由 cache_index 提供：
 *     cache_index_count()
 *     cache_index_asset_at(ordinal, out, cap)   按 used_at 倒序的第 ordinal 位
 *     cache_index_rank(asset_id)                该 asset 的位次（0 = 最新）
 *
 * 声明放在 cache_index.h 而不是这里，是本组件既有的分工：本头文件只导出
 * 「文件/挂载/淘汰」这层门面，索引的形状与查询在 cache_index.h。这里再写一遍
 * 同一个符号的原型只有坏处 —— `cache_index_count` 已经在 cache_index.h 以
 * `size_t` 声明，两处返回类型一旦不一致就是编译期错误（而 app_photo 同时包含两个头）。
 *
 * 三条不变量（与索引其它接口一致，调用方必须当契约看）：
 *   1. 只读：快照不改 used_at、不动 pin、不产生淘汰；
 *   2. 索引只记 L1（APP_CACHE_LAYER_L1），所以「能浏览到的」== 「能直接上屏的」，
 *      浏览不需要任何下载；
 *   3. 已解钉/被淘汰的条目不会出现 —— 快照永远与「文件真的在」一致。
 * ------------------------------------------------------------------------- */

#ifdef __cplusplus
}
#endif
