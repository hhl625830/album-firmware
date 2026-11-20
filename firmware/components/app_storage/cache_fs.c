/**
 * cache_fs.c — SD 缓存文件层（见 cache_fs.h）
 */
#define _POSIX_C_SOURCE 200809L /* opendir/fileno/statvfs 在 -std=c11 下默认不暴露 */

#include "cache_fs.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static char     s_root[CFS_ROOT_MAX];
static bool     s_ready;
static uint32_t s_budget_items;
static uint32_t s_budget_bytes;

/* ---------------------------------------------------------------- 纯规则 */

bool cfs_layer_valid(const char *layer)
{
    return layer != NULL && (strcmp(layer, CFS_LAYER_L0) == 0 ||
                             strcmp(layer, CFS_LAYER_L1) == 0 ||
                             strcmp(layer, CFS_LAYER_L2) == 0);
}

bool cfs_id_valid(const char *asset_id)
{
    if (asset_id == NULL) {
        return false;
    }
    if (strlen(asset_id) != 36U) {
        return false;
    }
    for (size_t i = 0; i < 36U; i++) {
        const char c = asset_id[i];
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (c != '-') {
                return false;
            }
            continue;
        }
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) {
            return false;
        }
    }
    return true;
}

static app_err_t layer_dir(const char *layer, char *out, size_t cap)
{
    const int n = snprintf(out, cap, "%s/%s", s_root, layer);
    return (n > 0 && (size_t)n < cap) ? APP_OK : APP_ERR_INVALID_ARG;
}

app_err_t cfs_path(const char *asset_id, const char *layer, bool part, char *out, size_t cap)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (out == NULL || cap == 0) {
        return APP_ERR_INVALID_ARG;
    }
    if (!cfs_id_valid(asset_id) || !cfs_layer_valid(layer)) {
        return APP_ERR_INVALID_ARG;
    }
    const int n = snprintf(out, cap, "%s/%s/%s.jpg%s", s_root, layer, asset_id, part ? ".part" : "");
    if (n <= 0 || (size_t)n >= cap) {
        return APP_ERR_INVALID_ARG; /* 宁可不写，也不截断出另一个合法路径 */
    }
    return APP_OK;
}

/* ---------------------------------------------------------------- 初始化 */

app_err_t cfs_init(const cfs_cfg_t *cfg)
{
    if (cfg == NULL || cfg->root == NULL || cfg->slots == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    const size_t rl = strlen(cfg->root);
    if (rl == 0 || rl >= CFS_ROOT_MAX) {
        return APP_ERR_INVALID_ARG;
    }

    const app_err_t err = cache_index_attach(cfg->slots, cfg->slots_cap);
    if (err != APP_OK) {
        return err;
    }

    memcpy(s_root, cfg->root, rl + 1U);
    size_t n = rl;
    while (n > 1U && s_root[n - 1U] == '/') {
        s_root[--n] = '\0'; /* "/sdcard/cache/" 与不带斜杠必须是同一个根，否则路径会出 "//" */
    }

    s_budget_items = (cfg->budget_items == 0U) ? 1U : cfg->budget_items;
    s_budget_bytes = (cfg->budget_bytes == 0U) ? 1U : cfg->budget_bytes;

    if (mkdir(s_root, 0777) != 0 && errno != EEXIST) {
        s_ready = false;
        return APP_ERR_IO;
    }

    /* 层目录也在这里建好：落盘路径不能依赖「先跑过一次扫描」这种隐式前置，
     * 否则首次开机（扫描失败/被跳过）时每张图都会因为 fopen 失败而丢 */
    static const char *const layers[] = { CFS_LAYER_L1, CFS_LAYER_L0, CFS_LAYER_L2 };
    for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
        char dir[CFS_PATH_MAX];
        if (layer_dir(layers[i], dir, sizeof(dir)) != APP_OK) {
            s_ready = false;
            return APP_ERR_IO;
        }
        if (mkdir(dir, 0777) != 0 && errno != EEXIST) {
            s_ready = false;
            return APP_ERR_IO;
        }
    }

    s_ready = true;
    return APP_OK;
}

bool cfs_ready(void)
{
    return s_ready;
}

/* ---------------------------------------------------------------- 写路径 */

app_err_t cfs_put_part(const char *asset_id, const char *layer,
                       uint32_t offset, const void *data, size_t len)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (data == NULL && len > 0) {
        return APP_ERR_INVALID_ARG;
    }

    char path[CFS_PATH_MAX];
    app_err_t err = cfs_path(asset_id, layer, true, path, sizeof(path));
    if (err != APP_OK) {
        return err;
    }

    /* offset==0 直接 "wb"：新建即截断，不需要额外的 ftruncate 路径，
     * 也顺手处理了「服务端忽略 Range、必须从头覆盖」这种情形 */
    FILE *f = (offset == 0U) ? fopen(path, "wb") : fopen(path, "r+b");
    if (f == NULL) {
        if (errno == ENOENT) {
            return APP_ERR_NOT_CACHED; /* 续传点没有分片：调用方该从头来 */
        }
        return (errno == ENOSPC) ? APP_ERR_NO_SPACE : APP_ERR_IO;
    }

    if (offset > 0U) {
        if (fseek(f, 0, SEEK_END) != 0) {
            fclose(f);
            return APP_ERR_IO;
        }
        const long have = ftell(f);
        if (have < 0 || (unsigned long)have != (unsigned long)offset) {
            fclose(f);
            return APP_ERR_INVALID_STATE; /* 偏移与磁盘不一致，见 cache_fs.h */
        }
    }

    if (len > 0 && fwrite(data, 1, len, f) != len) {
        const app_err_t werr = (errno == ENOSPC) ? APP_ERR_NO_SPACE : APP_ERR_IO;
        fclose(f);
        return werr;
    }
    if (fclose(f) != 0) {
        return APP_ERR_IO;
    }
    return APP_OK;
}

app_err_t cfs_part_size(const char *asset_id, const char *layer, uint32_t *out_bytes)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (out_bytes == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    char path[CFS_PATH_MAX];
    app_err_t err = cfs_path(asset_id, layer, true, path, sizeof(path));
    if (err != APP_OK) {
        return err;
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return APP_ERR_NOT_CACHED;
    }
    *out_bytes = (uint32_t)st.st_size;
    return APP_OK;
}

/* 只删 L1：索引只跟踪 L1，L0/L2 的文件不进索引也就不由这里清 */
static void unlink_asset_l1(const char *asset_id)
{
    char path[CFS_PATH_MAX];
    if (cfs_path(asset_id, CFS_LAYER_L1, false, path, sizeof(path)) == APP_OK) {
        (void)unlink(path);
    }
}

/**
 * 某一层的正式文件是否已经在盘上。
 *
 * 与 cfs_path 的区别（这个区别害过一次）：cfs_path **只拼路径**，文件不存在
 * 也返回 APP_OK。拿它当存在性判断，就会「以为已经有了、跳过下载」，
 * 而真正去读的时候是 NOT_CACHED —— 现象是候选条永远空卡片、日志里没有任何失败。
 */
app_err_t cfs_has(const char *asset_id, const char *layer, bool *out)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    char path[CFS_PATH_MAX];
    const app_err_t err = cfs_path(asset_id, layer, false, path, sizeof(path));
    if (err != APP_OK) {
        return err;
    }

    struct stat st;
    *out = (stat(path, &st) == 0) && S_ISREG(st.st_mode);
    return APP_OK;
}

app_err_t cfs_discard(const char *asset_id, const char *layer)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }

    /* 只允许动不进索引的层：L1 由索引/淘汰统一管，从这里删会留下幽灵条目 */
    if (layer != NULL && strcmp(layer, CFS_LAYER_L1) == 0) {
        return APP_ERR_INVALID_ARG;
    }

    char path[CFS_PATH_MAX];
    app_err_t err = cfs_path(asset_id, layer, false, path, sizeof(path));
    if (err != APP_OK) {
        return err;
    }

    bool failed = false;
    if (unlink(path) != 0 && errno != ENOENT) {
        failed = true;
    }
    /* 半成品分片一起删：留着它下次会被当成续传起点，从一段谁也不再关心的偏移接着写 */
    if (cfs_path(asset_id, layer, true, path, sizeof(path)) == APP_OK) {
        if (unlink(path) != 0 && errno != ENOENT) {
            failed = true;
        }
    }
    return failed ? APP_ERR_IO : APP_OK;
}

/* ---------------------------------------------------------------- 淘汰执行 */

static void deficit(uint32_t extra_bytes, bool adding, uint32_t *need_bytes, uint32_t *need_items)
{
    const uint32_t bytes = cache_index_bytes();
    const size_t   cnt   = cache_index_count();
    const size_t   want  = cnt + (adding ? 1U : 0U);

    const uint32_t over_b = bytes + extra_bytes;
    *need_bytes = (over_b > s_budget_bytes) ? (over_b - s_budget_bytes) : 0U;
    *need_items = (want > (size_t)s_budget_items) ? (uint32_t)(want - (size_t)s_budget_items) : 0U;
}

/**
 * 一直删到「再加 extra_bytes / 再加一张」也不超预算为止。
 * 每批都重新算缺口：淘汰计划的单位是整张图，删完往往多出一个零头，
 * 用固定缺口反复减法会差一条，重新算最不容易错。
 */
static app_err_t drop_until(uint32_t extra_bytes, bool adding, size_t *out_freed, size_t *out_items)
{
    size_t freed = 0;
    size_t items = 0;

    for (int guard = 0; guard < 64; guard++) {
        uint32_t need_b = 0;
        uint32_t need_n = 0;
        deficit(extra_bytes, adding, &need_b, &need_n);
        if (need_b == 0U && need_n == 0U) {
            if (out_freed != NULL) {
                *out_freed = freed;
            }
            if (out_items != NULL) {
                *out_items = items;
            }
            return APP_OK;
        }

        char      ids[CFS_EVICT_BATCH][APP_CACHE_ID_MAX];
        const int n = cache_index_evict_plan(need_b, need_n, ids, CFS_EVICT_BATCH);
        if (n == APP_ERR_NO_SPACE) {
            return APP_ERR_NO_SPACE; /* 只剩 pinned：清不动了，交给调用方降级 */
        }
        if (n < 0) {
            return (app_err_t)n;
        }

        for (int i = 0; i < n; i++) {
            const uint32_t sz = cache_index_size(ids[i]);
            unlink_asset_l1(ids[i]);
            (void)cache_index_drop(ids[i]);
            freed += sz;
            items++;
        }
    }

    /* 64 批还没清完，说明预算配置本身不合理（例如 budget_bytes 小于单张图） */
    return APP_ERR_BUSY;
}

app_err_t cfs_make_room(size_t need_bytes, size_t *freed_bytes)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (need_bytes > UINT32_MAX) {
        return APP_ERR_NO_SPACE;
    }
    return drop_until((uint32_t)need_bytes, true, freed_bytes, NULL);
}

/* ---------------------------------------------------------------- 转正 */

app_err_t cfs_commit(const char *asset_id, const char *layer, size_t total_bytes)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (total_bytes == 0U || total_bytes > UINT32_MAX) {
        return APP_ERR_INVALID_ARG;
    }

    char part[CFS_PATH_MAX];
    char fin[CFS_PATH_MAX];
    app_err_t err = cfs_path(asset_id, layer, true, part, sizeof(part));
    if (err != APP_OK) {
        return err;
    }
    err = cfs_path(asset_id, layer, false, fin, sizeof(fin));
    if (err != APP_OK) {
        return err;
    }

    struct stat st;
    if (stat(part, &st) != 0 || !S_ISREG(st.st_mode)) {
        return APP_ERR_NOT_CACHED;
    }
    if ((size_t)st.st_size != total_bytes) {
        /* 长度不符 = 这份分片已经不可信。**必须删掉**：它的长度就是下一轮 Range 的起点，
         * 留着会让后续每一次续传都钉死在错误偏移上（表现为「这张图永远下不完」）。 */
        (void)unlink(part);
        return APP_ERR_HASH_MISMATCH;
    }

    if (rename(part, fin) != 0) {
        return APP_ERR_IO;
    }

    /* 只有 L1 进索引：设备只展示 L1，其余层若也登记会把同一张图按层重复计数，
     * 让 2000 张的双阈值提前爆掉 */
    if (strcmp(layer, CFS_LAYER_L1) != 0) {
        return APP_OK;
    }

    err = cache_index_admit(asset_id, (uint32_t)total_bytes);
    if (err == APP_ERR_NO_SPACE) {
        size_t freed = 0;
        if (cfs_make_room(total_bytes, &freed) == APP_OK) {
            err = cache_index_admit(asset_id, (uint32_t)total_bytes);
        }
    }
    if (err == APP_ERR_NO_SPACE) {
        /* 腾不出空间。文件留在盘上（下次开机扫描还会见到它），但这次调用失败，
         * 让上层按「本机放不下」降级 —— 不能谎报成功，否则屏上永远是空的 */
        return APP_ERR_NO_SPACE;
    }
    if (err != APP_OK) {
        return APP_ERR_IO;
    }

    /* 落一张就地对一次预算：预算不变量如果只在 reserve 时维持，那么
     * 「连续几条命令之间没人调 reserve」的那一瞬间，张数/字节是可以超的，
     * 而超了之后最快的发现者是下一次开机 —— 那太晚了。
     * 刚转正的这张是最新的，正常情况下 LRU 不会选中它；但如果**单张就超预算**，
     * 它会被自己挤掉 —— 那种情况必须报 NO_SPACE，否则上层以为缓存好了，
     * 展示时才发现文件没了（屏幕空白，日志干净，最难查的一种） */
    size_t evicted = 0;
    (void)drop_until(0U, false, NULL, &evicted);
    if (cache_index_find(asset_id) < 0) {
        return APP_ERR_NO_SPACE;
    }
    return APP_OK;
}

app_err_t cfs_read(const char *asset_id, const char *layer,
                   void *buf, size_t cap, size_t *out_len)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (buf == NULL || out_len == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    char path[CFS_PATH_MAX];
    app_err_t err = cfs_path(asset_id, layer, false, path, sizeof(path));
    if (err != APP_OK) {
        return err;
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return APP_ERR_NOT_CACHED;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return APP_ERR_IO;
    }
    const long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return APP_ERR_IO;
    }
    if ((size_t)size > cap) {
        /* 回填真实大小，让调用方一次性分配够再读；不要把大图截断着解 */
        *out_len = (size_t)size;
        fclose(f);
        return APP_ERR_NO_SPACE;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return APP_ERR_IO;
    }
    const size_t got = (size == 0) ? 0U : fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        return APP_ERR_IO;
    }
    *out_len = got;
    return APP_OK;
}

/* ---------------------------------------------------------------- 启动扫描 */

/**
 * 认领一张正式文件。槽位满时不报错，而是**和索引里最旧的一张比，谁旧删谁**——
 * 这是零额外内存地实现「只留最新的 N 张」：不排序、不建临时数组，
 * 代价是每次要线性扫一遍最旧项（只在开机扫描、且只在槽位满时发生）。
 */
static app_err_t absorb(const char *asset_id, uint32_t bytes, uint64_t used_at, cfs_scan_report_t *rep)
{
    app_err_t err = cache_index_admit_at(asset_id, bytes, used_at);
    if (err == APP_OK) {
        rep->admitted++;
        return APP_OK;
    }
    if (err != APP_ERR_NO_SPACE) {
        return err;
    }

    uint64_t oldest_key = 0;
    if (cache_index_oldest_unpinned(&oldest_key) < 0 || oldest_key >= used_at) {
        return APP_ERR_NO_SPACE; /* 这张比盘上最旧的还旧：删它自己 */
    }

    char      victim[1][APP_CACHE_ID_MAX];
    const int n = cache_index_evict_plan(0U, 1U, victim, 1U);
    if (n < 1) {
        return APP_ERR_NO_SPACE;
    }
    unlink_asset_l1(victim[0]);
    (void)cache_index_drop(victim[0]);
    rep->evicted++;

    err = cache_index_admit_at(asset_id, bytes, used_at);
    if (err == APP_OK) {
        rep->admitted++;
    }
    return err;
}

static app_err_t scan_layer(const char *layer, cfs_scan_report_t *rep)
{
    char dir[CFS_PATH_MAX];
    if (layer_dir(layer, dir, sizeof(dir)) != APP_OK) {
        return APP_ERR_INVALID_ARG;
    }
    if (mkdir(dir, 0777) != 0 && errno != EEXIST) {
        return APP_ERR_IO;
    }

    DIR *d = opendir(dir);
    if (d == NULL) {
        return APP_ERR_IO;
    }

    const bool indexable = (strcmp(layer, CFS_LAYER_L1) == 0);
    unsigned   seen = 0;
    struct dirent *ent = NULL;

    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        if (++seen > CFS_SCAN_LIMIT) {
            rep->truncated = true;
            break;
        }

        char path[CFS_PATH_MAX];
        const int pn = snprintf(path, sizeof(path), "%s/%s", dir, name);
        if (pn <= 0 || (size_t)pn >= sizeof(path)) {
            rep->junk_removed++; /* 名字长到拼不出路径：本来就是垃圾 */
            continue;
        }

        const size_t nlen = strlen(name);

        /* 1) 掉电残留分片：一律删。半张图既不能进索引，也不能当作续传基础
         *    （它的长度可能正好是「写到一半」的偏移，续上去就是一张坏图） */
        if (nlen > 5U && strcmp(name + nlen - 5U, ".part") == 0) {
            if (unlink(path) == 0) {
                rep->part_removed++;
            }
            continue;
        }

        /* 2) 合法正式文件：{36 字符 uuid}.jpg */
        if (nlen == 40U && strcmp(name + 36, ".jpg") == 0) {
            char id[APP_CACHE_ID_MAX];
            memcpy(id, name, 36U);
            id[36] = '\0';
            if (cfs_id_valid(id)) {
                if (!indexable) {
                    continue; /* L0/L2 保留文件但不登记 */
                }
                struct stat st;
                if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
                    (void)unlink(path); /* 0 字节文件不可能是一张能显示的图 */
                    rep->junk_removed++;
                    continue;
                }
                const app_err_t err = absorb(id, (uint32_t)st.st_size, (uint64_t)st.st_mtime, rep);
                if (err == APP_ERR_NO_SPACE) {
                    (void)unlink(path);
                    rep->evicted++;
                }
                continue;
            }
        }

        /* 3) 其它一切：我们自己的目录里不该有别的东西（FAT 长名垃圾、别的程序写的文件）。
         *    这里敢删，是因为 root 由本组件独占创建，不接受外部往里面丢东西 */
        if (unlink(path) == 0) {
            rep->junk_removed++;
        }
    }

    closedir(d);
    return APP_OK;
}

app_err_t cfs_scan(cfs_scan_report_t *out)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }
    if (out == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    /* L1 先扫：它才是索引关心的那层，先认领可以让后面的层只做清理 */
    static const char *const layers[] = { CFS_LAYER_L1, CFS_LAYER_L0, CFS_LAYER_L2 };
    for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
        const app_err_t err = scan_layer(layers[i], out);
        if (err != APP_OK) {
            out->bytes = cache_index_bytes();
            return err;
        }
    }

    size_t evicted = 0;
    const app_err_t err = drop_until(0U, false, NULL, &evicted);
    out->evicted = (uint16_t)(out->evicted + evicted);
    out->bytes = cache_index_bytes();

    if (err == APP_ERR_NO_SPACE) {
        return APP_OK; /* 全是 pinned / 或单张就超预算：扫完就好，别让开机挂在这 */
    }
    return err;
}

/* ---------------------------------------------------------------- 维护 */

app_err_t cfs_purge(void)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }

    app_err_t result = APP_OK;
    static const char *const layers[] = { CFS_LAYER_L1, CFS_LAYER_L0, CFS_LAYER_L2 };

    for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
        char dir[CFS_PATH_MAX];
        if (layer_dir(layers[i], dir, sizeof(dir)) != APP_OK) {
            result = APP_ERR_INVALID_ARG;
            continue;
        }
        DIR *d = opendir(dir);
        if (d == NULL) {
            if (errno != ENOENT) {
                result = APP_ERR_IO;
            }
            continue;
        }

        struct dirent *ent = NULL;
        while ((ent = readdir(d)) != NULL) {
            const char *name = ent->d_name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
                continue;
            }
            char path[CFS_PATH_MAX];
            const int pn = snprintf(path, sizeof(path), "%s/%s", dir, name);
            if (pn <= 0 || (size_t)pn >= sizeof(path)) {
                continue;
            }
            if (unlink(path) != 0 && errno != ENOENT) {
                result = APP_ERR_IO;
            }
        }
        closedir(d);
    }

    /* 索引必须跟着清：留着会出现「索引说有、文件已被删」，下次命中缓存直接解一张不存在的图 */
    cache_index_reset();
    return result;
}

app_err_t cfs_stats(uint16_t *count, uint32_t *bytes, uint32_t *free_bytes)
{
    if (!s_ready) {
        return APP_ERR_INVALID_STATE;
    }

    if (count != NULL) {
        const size_t n = cache_index_count();
        *count = (n > UINT16_MAX) ? UINT16_MAX : (uint16_t)n;
    }
    if (bytes != NULL) {
        *bytes = cache_index_bytes();
    }
    if (free_bytes != NULL) {
        struct statvfs vfs;
        if (statvfs(s_root, &vfs) != 0) {
            *free_bytes = 0;
            return APP_ERR_IO;
        }
        const uint64_t free_b = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        *free_bytes = (free_b > UINT32_MAX) ? UINT32_MAX : (uint32_t)free_b;
    }
    return APP_OK;
}
