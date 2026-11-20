/**
 * cache_fs.h — SD 缓存文件层：路径规则、两阶段落盘、启动重建、淘汰执行（技术方案 §4.5 / §4.6）
 *
 * 分工：`cache_index` 决定「谁该留」，本文件决定「文件怎么放、怎么原子地可见、
 * 掉电之后怎么把磁盘重新变回一份可信的索引」。两者都不碰网络，也都不认识 asset 的业务含义。
 *
 * ## 为什么用 POSIX stdio 而不是 esp_vfs_fat 专用 API
 *
 * ESP-IDF 的 FAT VFS 实现了 fopen/unlink/rename/opendir/statvfs 这一整套，行为和桌面 POSIX
 * 一致。用标准接口写，这套「掉电残留、半张图、垃圾文件名」的代码就能在 Mac 上用真实临时目录
 * 跑单测（`t_cache_fs.c`），而不必插卡、不必等一次真掉电。真机上只是把 root 换成 `/sdcard/cache`。
 *
 * ## 三条不可违反的规则
 *
 *   1. **未 commit 的文件不可见**：写入永远落在 `{uuid}.jpg.part`，校验长度后再 rename。
 *      rename 在 FAT VFS 上是原子的，于是展示层要么看到旧图 / 没图，要么看到完整的新图，
 *      不存在「读到一半的 JPEG」。
 *   2. **字节数不符的分片必须删掉**，不能留着续传：它的长度就是下一轮 `Range` 的起点，
 *      留着等于把后续每一次续传都钉死在错误偏移上（表现为「同一张图永远下不完」）。
 *   3. **启动扫描是唯一的重建来源**：索引不落盘。掉电后靠 mtime 把 LRU 顺序还原，
 *      顺便清掉 `.part` 残留与我们自己目录里的任何陌生文件。
 *
 * ## 目录布局
 *
 *   {root}/L1/{uuid}.jpg          已 commit 的展示图（唯一进索引的一层）
 *   {root}/L1/{uuid}.jpg.part     写入中的分片（启动时一律清）
 *   {root}/L0、{root}/L2          预留层：文件保留但不进索引（设备只展示 L1）
 *
 * 本文件不依赖 ESP-IDF，host 可单测（infra/ci/check_fw_host.sh）。
 * 线程约束：单写多读 —— 写只允许 app_storage 的任务（或调用它的 photo 任务）；
 * 读可以来自展示任务，靠 rename 原子性保证不会读到半张图。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "cache_index.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CFS_ROOT_MAX      48U   /* "/sdcard/cache" 这类挂载内路径 */
#define CFS_PATH_MAX     128U
#define CFS_SCAN_LIMIT  4096U   /* 单层目录条目上限：防目录被写爆时开机扫描无限拖 */
#define CFS_EVICT_BATCH   16U   /* 一批淘汰条数：栈上 16×40B，够用且不压 photo 任务的 12KB 栈 */

#define CFS_LAYER_L0 "L0"
#define CFS_LAYER_L1 "L1"
#define CFS_LAYER_L2 "L2"

typedef struct {
    const char          *root;        /* 缓存根目录；测试传 mkdtemp 出来的临时目录 */
    cache_index_entry_t *slots;       /* 索引槽位，调用方一次性分配（设备 PSRAM / 测试静态数组） */
    size_t               slots_cap;
    uint32_t             budget_items; /* 双阈值：张数上限（0 视为 1，不做无限缓存） */
    uint32_t             budget_bytes; /* 双阈值：字节上限 */
} cfs_cfg_t;

/** 启动扫描结果：全部进日志与遥测，异常项不该只存在于 printf 里 */
typedef struct {
    uint16_t admitted;      /* 认领的正式文件（进了索引） */
    uint16_t junk_removed;  /* 清掉的非法文件名 / 空文件 */
    uint16_t part_removed;  /* 清掉的掉电残留分片 */
    uint16_t evicted;       /* 超预算或槽位不足被淘汰的 */
    uint32_t bytes;         /* 认领后的索引总字节 */
    bool     truncated;     /* 目录条目超过 CFS_SCAN_LIMIT，剩余未处理 */
} cfs_scan_report_t;

/** 绑定槽位 + 建根目录；不扫描（扫描单独调用，便于把结果打进日志） */
app_err_t cfs_init(const cfs_cfg_t *cfg);
bool      cfs_ready(void);

/* ---------------------------------------------------------------- 纯规则 */

/**
 * asset_id 必须是 36 字符 uuid（十六进制 + 4 个连字符）。
 * 这条白名单同时是**路径安全边界**：只允许 [0-9a-fA-F-]，于是 `..`、`/`、`\0` 全部不可达，
 * 不需要再做「拼完路径再检查有没有 ..」这种容易漏的二次校验。
 */
bool cfs_id_valid(const char *asset_id);

bool cfs_layer_valid(const char *layer);

/** 拼路径。part=true 得到 `{uuid}.jpg.part`。路径超长直接报错，不截断 */
app_err_t cfs_path(const char *asset_id, const char *layer, bool part, char *out, size_t cap);

/* ---------------------------------------------------------------- 写路径 */

/**
 * 追加一段字节。offset==0 表示从头写（先清空已有分片），offset>0 表示续传。
 *
 * 续传时要求已有分片长度**正好等于** offset：不等说明调用方记错了偏移
 * （例如服务端忽略了 Range，另一端还按内存里的 total 在写），此时宁可报
 * `APP_ERR_INVALID_STATE` 让它重新读一次长度，也不能写出一个中间有洞的文件 ——
 * 洞会被后续 rename 变成一张「长度正确、内容是垃圾」的图。
 */
app_err_t cfs_put_part(const char *asset_id, const char *layer,
                       uint32_t offset, const void *data, size_t len);

/** 已落盘分片长度；没有分片返回 APP_ERR_NOT_CACHED */
app_err_t cfs_part_size(const char *asset_id, const char *layer, uint32_t *out_bytes);

/**
 * 转正：长度校验 + 原子 rename + 登记索引。
 * 长度不符返回 APP_ERR_HASH_MISMATCH **并且删除分片**（见文件头规则 2）。
 */
app_err_t cfs_commit(const char *asset_id, const char *layer, size_t total_bytes);

/** 把已 commit 的整张图读进调用方缓冲区。缓冲区不够时 *out_len 回填真实大小 */
app_err_t cfs_read(const char *asset_id, const char *layer,
                   void *buf, size_t cap, size_t *out_len);

/* ---------------------------------------------------------------- 维护 */

/**
 * 启动扫描：建层目录 → 清 `.part` 与陌生文件 → 按 mtime 认领 L1 正式文件
 * → 按双阈值淘汰到预算内。可重复调用（幂等）。
 */
app_err_t cfs_scan(cfs_scan_report_t *out);

/**
 * 为即将落盘的一张图腾出空间：need_bytes 字节 + 1 个名额。
 * 成功时 *freed_bytes 回填实际释放的字节数；腾不出来返回 APP_ERR_NO_SPACE。
 */
app_err_t cfs_make_room(size_t need_bytes, size_t *freed_bytes);

/** 清空本户缓存（purge_all / 换户）：删文件 + 清索引，pinned 一并作废 */
app_err_t cfs_purge(void);

/**
 * 某一层的正式文件是否已经在盘上（含目录项检查）。
 *
 * **不要用 cfs_path 的存在性来替代它**：cfs_path 只拼路径，文件不存在也返回 OK。
 */
app_err_t cfs_has(const char *asset_id, const char *layer, bool *out);

/**
 * 删掉某一层的正式文件与半成品分片。
 *
 * 只给**不进索引的层**用（L2 缩略图、L0）：它们没有 LRU 条目，容量不由索引约束，
 * 谁把它们写进来就得负责把它们清掉。L1 请走索引淘汰（cfs_make_room / cfs_purge），
 * 否则会出现「索引说有、文件已删」的幽灵条目。
 * 文件本来不存在也算成功（幂等）。
 */
app_err_t cfs_discard(const char *asset_id, const char *layer);

/** 统计：索引张数 / 索引字节 / 文件系统剩余字节 */
app_err_t cfs_stats(uint16_t *count, uint32_t *bytes, uint32_t *free_bytes);

#ifdef __cplusplus
}
#endif
