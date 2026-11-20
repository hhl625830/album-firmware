/**
 * t_cache_fs.c — 缓存文件层测试（真实临时目录 + 真实 POSIX 文件操作）
 *
 * 这一层要回答的是「掉电之后盘上剩下什么、我们能不能如实说清」，
 * 所以不 mock 文件系统：用 mkdtemp 造一个真目录，用真 unlink/rename/stat 跑，
 * ASan 开着。能在 Mac 上复现的现场事故，就不该留到插卡之后才发现：
 *
 *   - 写到一半掉电 → 留下 {uuid}.jpg.part（必须被启动扫描清掉，且不能当续传基础）
 *   - 服务端忽略 Range → 旧尾巴留在文件里（必须整段覆盖写，长度校验要挡住）
 *   - 目录里混进陌生文件 → 扫描要清掉（FAT 长名垃圾/别的程序写的）
 *   - 满 2000 张 / 1GB → 按 mtime 的 LRU 顺序淘汰，且永不淘汰屏上那张
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* macOS 上 mkdtemp/ftruncate 这类要在 full 级别才声明 */

#include "t.h"

#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include "app_err.h"
#include "app_storage.h"
#include "cache_fs.h"
#include "cache_index.h"

#define SLOTS 16U

static cache_index_entry_t s_slots[SLOTS];
static char                s_root[128];

#define A1 "11111111-1111-4111-8111-111111111111"
#define A2 "22222222-2222-4222-8222-222222222222"
#define A3 "33333333-3333-4333-8333-333333333333"
#define A4 "44444444-4444-4444-8444-444444444444"
#define A5 "55555555-5555-4555-8555-555555555555"

/* ------------------------------------------------------------------ 夹具 */

static void uuid_at(char *out, size_t cap, unsigned i)
{
    snprintf(out, cap, "%08x-0000-4000-8000-000000000000", i);
}

/** 每个用例一个独立目录：{pid}-{序号}，不依赖 mkdtemp（-std=c11 严格模式下它不声明） */
static const char *fresh_root(void)
{
    static unsigned seq;
    seq++;
    snprintf(s_root, sizeof(s_root), "/tmp/cfs-test-%ld-%u", (long)getpid(), seq);
    (void)rmdir(s_root); /* 同号残留：上一次异常退出才会遇到，顺手清掉 */
    if (mkdir(s_root, 0777) != 0) {
        printf("  FAIL 建临时目录失败 %s\n", s_root);
        exit(1);
    }
    return s_root;
}

static app_err_t init_fs(uint32_t budget_items, uint32_t budget_bytes)
{
    const cfs_cfg_t cfg = {
        .root = s_root,
        .slots = s_slots,
        .slots_cap = SLOTS,
        .budget_items = budget_items,
        .budget_bytes = budget_bytes,
    };
    return cfs_init(&cfg);
}

static app_err_t init_default(void)
{
    return init_fs(APP_CACHE_BUDGET_ITEMS, APP_CACHE_BUDGET_BYTES);
}

static void mkdir_if_needed(const char *path)
{
    (void)mkdir(path, 0777);
}

/** 造一个内容可预测的文件（第 i 字节 = i & 0xff），并设定 mtime */
static void make_file_at(const char *path, size_t len, time_t mtime)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        printf("  FAIL 造文件失败 %s\n", path);
        exit(1);
    }
    for (size_t i = 0; i < len; i++) {
        fputc((int)(i & 0xffU), f);
    }
    fclose(f);
    if (mtime != 0) {
        struct utimbuf ut;
        ut.actime = mtime;
        ut.modtime = mtime;
        (void)utime(path, &ut);
    }
}

static void make_in_layer(const char *layer, const char *name, size_t len, time_t mtime)
{
    char dir[256];
    char path[320];
    snprintf(dir, sizeof(dir), "%s/%s", s_root, layer);
    mkdir_if_needed(dir);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    make_file_at(path, len, mtime);
}

static bool dir_exists(const char *layer)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", s_root, layer);
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool exists(const char *layer, const char *name)
{
    char path[320];
    snprintf(path, sizeof(path), "%s/%s/%s", s_root, layer, name);
    struct stat st;
    return stat(path, &st) == 0;
}

static long file_size(const char *layer, const char *name)
{
    char path[320];
    snprintf(path, sizeof(path), "%s/%s/%s", s_root, layer, name);
    struct stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    return (long)st.st_size;
}

static int count_entries(const char *layer)
{
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", s_root, layer);
    DIR *d = opendir(dir);
    if (d == NULL) {
        return 0;
    }
    int n = 0;
    struct dirent *e = NULL;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

static void rm_tree(void)
{
    static const char *const layers[] = { "L0", "L1", "L2" };
    for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
        char dir[256];
        snprintf(dir, sizeof(dir), "%s/%s", s_root, layers[i]);
        DIR *d = opendir(dir);
        if (d == NULL) {
            continue;
        }
        struct dirent *e = NULL;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
                continue;
            }
            char path[320];
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            (void)unlink(path);
        }
        closedir(d);
        (void)rmdir(dir);
    }
    (void)rmdir(s_root);
}

/* ------------------------------------------------------------------ 用例 */

static void test_path_rules(void)
{
    t_eq_int(cfs_path(A1, "L1", false, (char[CFS_PATH_MAX]){0}, CFS_PATH_MAX), APP_ERR_INVALID_STATE,
             "1.1 未初始化时拼路径 → INVALID_STATE");

    fresh_root();
    t_eq_int(init_default(), APP_OK, "1.2 初始化成功");

    char p[CFS_PATH_MAX];
    t_eq_int(cfs_path(A1, "L1", false, p, sizeof(p)), APP_OK, "1.3 合法路径");

    char want[CFS_PATH_MAX];
    snprintf(want, sizeof(want), "%s/L1/%s.jpg", s_root, A1);
    t_eq_str(p, want, "1.4 正式文件落成 {root}/L1/{uuid}.jpg");

    t_eq_int(cfs_path(A1, "L1", true, p, sizeof(p)), APP_OK, "1.5 分片路径");
    snprintf(want, sizeof(want), "%s/L1/%s.jpg.part", s_root, A1);
    t_eq_str(p, want, "1.6 分片以 .part 结尾");

    /* 路径安全：只认 uuid 形状，于是 .. / 绝对路径 根本进不来 */
    t_eq_int(cfs_path("../../etc/passwd", "L1", false, p, sizeof(p)), APP_ERR_INVALID_ARG,
             "1.7 路径穿越被拒");
    t_eq_int(cfs_path("1111111-1111-4111-8111-111111111111", "L1", false, p, sizeof(p)), APP_ERR_INVALID_ARG,
             "1.8 少一位的 uuid 被拒");
    t_eq_int(cfs_path("11111111x1111-4111-8111-111111111111", "L1", false, p, sizeof(p)), APP_ERR_INVALID_ARG,
             "1.9 分隔符不是 '-' 被拒");
    t_eq_int(cfs_path("111111111111411181111111111111111111", "L1", false, p, sizeof(p)), APP_ERR_INVALID_ARG,
             "1.10 无连字符被拒");
    t_eq_int(cfs_path(A1, "L9", false, p, sizeof(p)), APP_ERR_INVALID_ARG, "1.11 未知层被拒");
    t_eq_int(cfs_path(A1, "l1", false, p, sizeof(p)), APP_ERR_INVALID_ARG, "1.12 层名大小写敏感");
    t_eq_int(cfs_path(A1, "L1", false, p, 8), APP_ERR_INVALID_ARG, "1.13 缓冲不足时报错而不是截断");

    t_true(cfs_id_valid(A1), "1.14 uuid 校验通过");
    t_true(cfs_id_valid("AABBCCDD-1111-4111-8111-111111111111"), "1.15 大写十六进制也接受");
    t_true(!cfs_id_valid(NULL), "1.16 NULL 不合法");

    t_eq_int(init_fs(APP_CACHE_BUDGET_ITEMS, APP_CACHE_BUDGET_BYTES), APP_OK, "1.17 重复初始化幂等");
    rm_tree();
}

static void test_part_and_commit(void)
{
    fresh_root();
    t_eq_int(init_default(), APP_OK, "2.1 初始化");

    uint32_t n = 0;
    t_eq_int(cfs_part_size(A1, "L1", &n), APP_ERR_NOT_CACHED, "2.2 没有分片 → NOT_CACHED");
    t_eq_int(cfs_commit(A1, "L1", 10), APP_ERR_NOT_CACHED, "2.3 没有分片时 commit → NOT_CACHED");

    const char chunk_a[100] = { 0 };
    t_eq_int(cfs_put_part(A1, "L1", 0, chunk_a, sizeof(chunk_a)), APP_OK, "2.4 首次落盘");
    t_eq_int(cfs_part_size(A1, "L1", &n), APP_OK, "2.5 查分片长度");
    t_eq_int((long)n, 100, "2.6 长度等于写入字节数");

    const char chunk_b[50] = { 1 };
    t_eq_int(cfs_put_part(A1, "L1", 100, chunk_b, sizeof(chunk_b)), APP_OK, "2.7 续传追加");
    t_eq_int(cfs_part_size(A1, "L1", &n), APP_OK, "2.8 再查长度");
    t_eq_int((long)n, 150, "2.9 续传后长度累加");

    t_eq_int(cfs_put_part(A1, "L1", 500, chunk_b, sizeof(chunk_b)), APP_ERR_INVALID_STATE,
             "2.10 偏移与磁盘不一致 → INVALID_STATE（不许写出带洞的文件）");
    t_eq_int(cfs_part_size(A1, "L1", &n), APP_OK, "2.11 失败不改变分片");
    t_eq_int((long)n, 150, "2.12 分片仍是 150 字节");

    t_eq_int(cfs_put_part(A2, "L1", 10, chunk_b, sizeof(chunk_b)), APP_ERR_NOT_CACHED,
             "2.13 没有分片却按续传写 → NOT_CACHED");

    /* 从头覆盖写：模拟服务端忽略 Range 后必须整段重写，否则旧尾巴会被 rename 成坏图 */
    const char small[30] = { 2 };
    t_eq_int(cfs_put_part(A1, "L1", 0, small, sizeof(small)), APP_OK, "2.14 从头覆盖写");
    t_eq_int(cfs_part_size(A1, "L1", &n), APP_OK, "2.15 覆盖后长度");
    t_eq_int((long)n, 30, "2.16 旧内容被截掉（不残留 150 字节尾巴）");

    /* 长度不符：必须删掉分片，否则下一轮 Range 起点就是错的 */
    t_eq_int(cfs_commit(A1, "L1", 999), APP_ERR_HASH_MISMATCH, "2.17 长度不符 → HASH_MISMATCH");
    t_eq_int(cfs_part_size(A1, "L1", &n), APP_ERR_NOT_CACHED, "2.18 坏分片被删掉（不再作为续传基础）");

    /* 正常转正 */
    const char body[200] = { 3 };
    t_eq_int(cfs_put_part(A2, "L1", 0, body, sizeof(body)), APP_OK, "2.19 落盘");
    t_eq_int(cfs_commit(A2, "L1", sizeof(body)), APP_OK, "2.20 转正成功");
    t_true(exists("L1", A2 ".jpg"), "2.21 正式文件存在");
    t_true(!exists("L1", A2 ".jpg.part"), "2.22 分片已消失");
    t_eq_int(file_size("L1", A2 ".jpg"), 200, "2.23 正式文件长度正确");
    t_true(cache_index_find(A2) >= 0, "2.24 L1 转正后登记索引");
    t_eq_int((long)cache_index_size(A2), 200, "2.25 索引字节与文件一致");

    /* 读回 */
    char buf[256];
    size_t got = 0;
    t_eq_int(cfs_read(A2, "L1", buf, sizeof(buf), &got), APP_OK, "2.26 读回成功");
    t_eq_int((long)got, 200, "2.27 读回长度正确");
    t_true(buf[0] == 3 && buf[1] == 0 && buf[199] == 0, "2.28 内容正确");

    t_eq_int(cfs_read(A2, "L1", buf, 10, &got), APP_ERR_NO_SPACE, "2.29 缓冲不足 → NO_SPACE");
    t_eq_int((long)got, 200, "2.30 回填真实大小（调用方据此重新分配）");

    t_eq_int(cfs_read(A3, "L1", buf, sizeof(buf), &got), APP_ERR_NOT_CACHED, "2.31 未缓存 → NOT_CACHED");

    /* L2 落盘不登记索引：设备只展示 L1，按层登记会把同一张图重复计数 */
    t_eq_int(cfs_put_part(A3, "L2", 0, body, sizeof(body)), APP_OK, "2.32 L2 落盘");
    t_eq_int(cfs_commit(A3, "L2", sizeof(body)), APP_OK, "2.33 L2 转正");
    t_true(exists("L2", A3 ".jpg"), "2.34 L2 文件存在");
    t_true(cache_index_find(A3) < 0, "2.35 L2 不进索引");

    rm_tree();
}

static void test_boot_scan(void)
{
    fresh_root();
    t_eq_int(init_default(), APP_OK, "3.1 初始化");

    /* 掉电残留 + 垃圾 + 合法文件混在一起 */
    make_in_layer("L1", A1 ".jpg", 100, 1700000000);
    make_in_layer("L1", A2 ".jpg", 100, 1700000100);
    make_in_layer("L1", A3 ".jpg", 100, 1700000200);
    make_in_layer("L1", A4 ".jpg.part", 50, 0);             /* 写到一半掉电 */
    make_in_layer("L1", "notes.txt", 10, 0);                /* 陌生文件 */
    make_in_layer("L1", "abc.jpg", 10, 0);                  /* 名字不是 uuid */
    make_in_layer("L1", A1 ".jpg.old", 10, 0);              /* 备份残留 */
    make_in_layer("L1", A5 ".jpg", 0, 1700000300);          /* 0 字节：不可能是一张图 */
    make_in_layer("L2", A1 ".jpg", 30, 0);                  /* 预留层：保留但不管 */

    cfs_scan_report_t rep;
    t_eq_int(cfs_scan(&rep), APP_OK, "3.2 扫描成功");
    t_eq_int(rep.admitted, 3, "3.3 认领三张合法图");
    t_eq_int(rep.part_removed, 1, "3.4 清掉一个掉电残留分片");
    t_true(rep.junk_removed >= 3, "3.5 清掉陌生文件名与 0 字节文件");
    t_eq_int(rep.evicted, 0, "3.6 预算内不淘汰");
    t_eq_int((long)rep.bytes, 300, "3.7 认领字节数正确");
    t_true(!rep.truncated, "3.8 未截断");

    t_true(!exists("L1", A4 ".jpg.part"), "3.9 .part 残留已被删除");
    t_true(!exists("L1", "notes.txt"), "3.10 陌生文件已被删除");
    t_true(!exists("L1", "abc.jpg"), "3.11 非 uuid 名字已被删除");
    t_true(!exists("L1", A1 ".jpg.old"), "3.12 备份残留已被删除");
    t_true(exists("L2", A1 ".jpg"), "3.13 预留层文件保留");
    t_eq_int(count_entries("L1"), 3, "3.14 L1 只剩三张正式图");

    t_eq_int((long)cache_index_count(), 3, "3.15 索引重建三张");
    t_true(cache_index_find(A5) < 0, "3.16 0 字节文件不进索引");
    t_eq_int((long)cache_index_size(A2), 100, "3.17 索引里的大小等于文件大小");

    /* LRU 顺序来自 mtime：A1 最老 */
    char victims[4][APP_CACHE_ID_MAX];
    t_eq_int(cache_index_evict_plan(100, 0, victims, 4), 1, "3.18 需腾一张");
    t_eq_str(victims[0], A1, "3.19 最老的是 mtime 最小的 A1");

    /* 幂等：再扫一次不该重复计数，也不该删掉刚认领的文件 */
    t_eq_int(cfs_scan(&rep), APP_OK, "3.20 重复扫描成功");
    t_eq_int(rep.admitted, 3, "3.21 重复扫描认领数不变");
    t_eq_int(count_entries("L1"), 3, "3.22 文件没有被误删");

    /* 运行期新写的图必须比扫描出来的旧图「新」 */
    const char body[100] = { 9 };
    t_eq_int(cfs_put_part(A4, "L1", 0, body, sizeof(body)), APP_OK, "3.23 新图落盘");
    t_eq_int(cfs_commit(A4, "L1", sizeof(body)), APP_OK, "3.24 新图转正");
    t_eq_int(cache_index_evict_plan(100, 0, victims, 4), 1, "3.25 需腾一张");
    t_eq_str(victims[0], A1, "3.26 仍然先淘汰 mtime 最老的，而不是刚下的");

    rm_tree();
}

static void test_budget_items(void)
{
    fresh_root();
    t_eq_int(init_fs(2, APP_CACHE_BUDGET_BYTES), APP_OK, "4.1 张数阈值设为 2");

    const char body[100] = { 0 };
    for (unsigned i = 1; i <= 3; i++) {
        char id[40];
        uuid_at(id, sizeof(id), i);
        t_eq_int(cfs_put_part(id, "L1", 0, body, sizeof(body)), APP_OK, "4.2 落盘");
        t_eq_int(cfs_commit(id, "L1", sizeof(body)), APP_OK, "4.3 转正");
    }

    t_eq_int((long)cache_index_count(), 2, "4.4 超出张数阈值后只留两张");
    char first[40];
    uuid_at(first, sizeof(first), 1);
    t_true(cache_index_find(first) < 0, "4.5 最旧的一张被淘汰");
    t_true(!exists("L1", "00000001-0000-4000-8000-000000000000.jpg"), "4.6 它的文件也删掉了");
    t_eq_int(count_entries("L1"), 2, "4.7 盘上只剩两张");

    rm_tree();
}

static void test_budget_bytes(void)
{
    fresh_root();
    t_eq_int(init_fs(APP_CACHE_BUDGET_ITEMS, 400), APP_OK, "5.1 字节阈值设为 400");

    const char body[150] = { 0 };
    for (unsigned i = 1; i <= 3; i++) {
        char id[40];
        uuid_at(id, sizeof(id), i);
        t_eq_int(cfs_put_part(id, "L1", 0, body, sizeof(body)), APP_OK, "5.2 落盘");
        t_eq_int(cfs_commit(id, "L1", sizeof(body)), APP_OK, "5.3 转正");
    }

    t_true((long)cache_index_bytes() <= 400, "5.4 总字节不超过阈值");
    t_eq_int((long)cache_index_count(), 2, "5.5 淘汰到能装下为止（450→300）");

    /* 单张就超预算：明确报 NO_SPACE，不许谎报成功 */
    fresh_root();
    t_eq_int(init_fs(APP_CACHE_BUDGET_ITEMS, 100), APP_OK, "5.6 阈值 100");
    const char big[150] = { 0 };
    t_eq_int(cfs_put_part(A1, "L1", 0, big, sizeof(big)), APP_OK, "5.7 落盘");
    t_eq_int(cfs_commit(A1, "L1", sizeof(big)), APP_ERR_NO_SPACE, "5.8 单张超预算 → NO_SPACE");

    rm_tree();
}

static void test_make_room_and_pin(void)
{
    fresh_root();
    t_eq_int(init_fs(APP_CACHE_BUDGET_ITEMS, 600), APP_OK, "6.1 阈值 600 字节");

    const char body[200] = { 0 };
    t_eq_int(cfs_put_part(A1, "L1", 0, body, sizeof(body)), APP_OK, "6.2 落盘");
    t_eq_int(cfs_commit(A1, "L1", sizeof(body)), APP_OK, "6.3 转正");
    t_eq_int(cfs_put_part(A2, "L1", 0, body, sizeof(body)), APP_OK, "6.4 落盘");
    t_eq_int(cfs_commit(A2, "L1", sizeof(body)), APP_OK, "6.5 转正");

    size_t freed = 0;
    t_eq_int(cfs_make_room(100, &freed), APP_OK, "6.6 还有空间时不删东西");
    t_eq_int((long)freed, 0, "6.7 释放 0 字节");
    t_eq_int((long)cache_index_count(), 2, "6.8 两张都在");

    /* 钉住 A2（屏上那张），再要 900 字节：必须只删 A1 */
    t_eq_int(cache_index_pin(A2, true), APP_OK, "6.9 钉住当前展示");
    t_eq_int(cfs_make_room(400, &freed), APP_OK, "6.10 腾空间成功");
    t_true(freed >= 200, "6.11 至少释放一张的空间");
    t_true(cache_index_find(A1) < 0, "6.12 旧的被淘汰");
    t_true(cache_index_find(A2) >= 0, "6.13 屏上那张还在");
    t_true(exists("L1", A2 ".jpg"), "6.14 屏上那张的文件也还在");

    /* 剩下的空间怎么都不够 → NO_SPACE，而不是把 pinned 也删了 */
    t_eq_int(cfs_make_room(5000, &freed), APP_ERR_NO_SPACE, "6.15 只剩 pinned 时 → NO_SPACE");
    t_true(cache_index_find(A2) >= 0, "6.16 pinned 没有被牺牲");

    rm_tree();
}

static void test_slot_exhaustion_keeps_newest(void)
{
    fresh_root();
    /* 槽位数 = 预算张数，逼出「槽位满时按 mtime 换掉最旧的」这条路径 */
    t_eq_int(init_fs(SLOTS, APP_CACHE_BUDGET_BYTES), APP_OK, "7.1 张数阈值等于槽位数");

    for (unsigned i = 1; i <= SLOTS + 2U; i++) {
        char name[64];
        char id[40];
        uuid_at(id, sizeof(id), i);
        snprintf(name, sizeof(name), "%s.jpg", id);
        make_in_layer("L1", name, 100, (time_t)(1700000000 + (time_t)i * 10));
    }

    cfs_scan_report_t rep;
    t_eq_int(cfs_scan(&rep), APP_OK, "7.2 扫描成功");
    t_eq_int((long)cache_index_count(), (long)SLOTS, "7.3 索引装满到槽位上限");
    t_true(rep.evicted >= 2, "7.4 超额文件被淘汰并记数");

    /* 留下的必须是最新的那批：i=3..SLOTS+2 */
    char id[40];
    uuid_at(id, sizeof(id), 1);
    t_true(cache_index_find(id) < 0, "7.5 最旧的两张不在索引里");
    uuid_at(id, sizeof(id), 2);
    t_true(cache_index_find(id) < 0, "7.6 第二旧的也不在");
    uuid_at(id, sizeof(id), SLOTS + 2U);
    t_true(cache_index_find(id) >= 0, "7.7 最新的一张在索引里");
    t_true((long)count_entries("L1") <= (long)SLOTS, "7.8 盘上文件数不超过槽位");

    rm_tree();
}

static void test_purge_and_stats(void)
{
    fresh_root();
    t_eq_int(init_default(), APP_OK, "8.1 初始化");

    const char body[100] = { 0 };
    t_eq_int(cfs_put_part(A1, "L1", 0, body, sizeof(body)), APP_OK, "8.2 落盘");
    t_eq_int(cfs_commit(A1, "L1", sizeof(body)), APP_OK, "8.3 转正");
    t_eq_int(cfs_put_part(A2, "L2", 0, body, sizeof(body)), APP_OK, "8.4 L2 落盘");
    t_eq_int(cfs_commit(A2, "L2", sizeof(body)), APP_OK, "8.5 L2 转正");

    uint16_t count = 0;
    uint32_t bytes = 0;
    uint32_t free_b = 0;
    t_eq_int(cfs_stats(&count, &bytes, &free_b), APP_OK, "8.6 统计成功");
    t_eq_int(count, 1, "8.7 张数只算 L1");
    t_eq_int((long)bytes, 100, "8.8 字节只算 L1");
    t_true(free_b > 0, "8.9 剩余空间可读");

    t_eq_int(cfs_purge(), APP_OK, "8.10 清空成功");
    t_eq_int((long)cache_index_count(), 0, "8.11 索引清空");
    t_eq_int(count_entries("L1"), 0, "8.12 L1 文件清空");
    t_eq_int(count_entries("L2"), 0, "8.13 L2 文件也清空");
    t_eq_int(cfs_stats(&count, &bytes, &free_b), APP_OK, "8.14 清空后统计仍可读");
    t_eq_int((long)bytes, 0, "8.15 字节归零");

    rm_tree();
}

static void test_scan_creates_dirs(void)
{
    fresh_root();
    t_eq_int(init_default(), APP_OK, "9.1 初始化只建 root");
    t_true(dir_exists("L1"), "9.2 初始化即建好层目录（落盘不依赖「先扫一次」）");

    cfs_scan_report_t rep;
    t_eq_int(cfs_scan(&rep), APP_OK, "9.3 扫描时自动建层目录");
    t_eq_int(rep.admitted, 0, "9.4 空目录认领 0 张");
    t_eq_int(count_entries("L1"), 0, "9.5 L1 目录已可读");

    rm_tree();
}

int main(void)
{
    t_begin("cache_fs");
    test_path_rules();
    test_part_and_commit();
    test_boot_scan();
    test_budget_items();
    test_budget_bytes();
    test_make_room_and_pin();
    test_slot_exhaustion_keeps_newest();
    test_purge_and_stats();
    test_scan_creates_dirs();
    return t_summary();
}
