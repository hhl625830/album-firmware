/**
 * t_cache_index.c — 缓存索引与淘汰决策测试
 *
 * 最不能错的一条：**正在展示的照片不能被淘汰**。屏幕上的图突然消失，
 * 用户会以为相框坏了；这比「空间不够下载失败」严重得多。
 *
 * 第二不能错的是**重启后的 LRU 顺序**：启动扫描用 mtime 灌进 used_at，
 * 运行期用内部序号。两者必须共处同一单调空间，否则刚下载的新图会被当成最老的先淘汰。
 */
#include "t.h"

#include "app_err.h"
#include "cache_index.h"

#define SLOTS 8U

static cache_index_entry_t s_slots[SLOTS];

static void attach(void)
{
    (void)cache_index_attach(s_slots, SLOTS);
}

static void test_attach(void)
{
    /* 没 attach 时必须明确报错：静默当作「缓存为空」会让每条命令都重下一遍 */
    t_eq_int(cache_index_capacity(), 0, "0.1 未 attach 时容量为 0");
    t_eq_int(cache_index_admit("a-1", 100), APP_ERR_INVALID_STATE, "0.2 未 attach 时登记失败");
    t_eq_int(cache_index_find("a-1"), -1, "0.3 未 attach 时查不到");
    t_eq_int(cache_index_count(), 0, "0.4 未 attach 时计数为 0");

    t_eq_int(cache_index_attach(NULL, SLOTS), APP_ERR_INVALID_ARG, "0.5 空槽位拒绝");
    t_eq_int(cache_index_attach(s_slots, APP_CACHE_SLOTS_MIN - 1U), APP_ERR_INVALID_ARG, "0.6 容量过小拒绝");
    t_eq_int(cache_index_attach(s_slots, APP_CACHE_SLOTS_MAX + 1U), APP_ERR_INVALID_ARG, "0.7 容量越界拒绝");

    attach();
    t_eq_int(cache_index_capacity(), (long)SLOTS, "0.8 attach 后容量正确");
    t_eq_int(cache_index_count(), 0, "0.9 attach 后是空表");
}

static void test_admit_lookup(void)
{
    attach();

    t_eq_int(cache_index_find("a-1"), -1, "1.1 未命中返回 -1");

    t_eq_int(cache_index_admit("a-1", 1000), APP_OK, "1.2 登记成功");
    t_eq_int(cache_index_admit("a-2", 2000), APP_OK, "1.3 再登记一张");
    t_eq_int(cache_index_count(), 2, "1.4 计数正确");
    t_eq_int((long)cache_index_bytes(), 3000, "1.5 总字节正确");
    t_true(cache_index_find("a-1") >= 0, "1.6 可查到");
    t_eq_int((long)cache_index_size("a-1"), 1000, "1.7 单条字节可查");
    t_eq_int((long)cache_index_size("nope"), 0, "1.8 未登记条目字节为 0");

    /* 重下后大小变化，以最新为准，且不产生重复条目 */
    t_eq_int(cache_index_admit("a-1", 1500), APP_OK, "1.9 重复登记幂等");
    t_eq_int(cache_index_count(), 2, "1.10 不产生重复条目");
    t_eq_int((long)cache_index_bytes(), 3500, "1.11 字节按最新值统计");

    t_eq_int(cache_index_admit("", 10), APP_ERR_INVALID_ARG, "1.12 空 id 拒绝");
    t_eq_int(cache_index_admit(NULL, 10), APP_ERR_INVALID_ARG, "1.13 NULL id 拒绝");
}

static void test_touch(void)
{
    attach();
    (void)cache_index_admit("a-1", 100);
    (void)cache_index_admit("a-2", 100);

    bool hit = false;
    t_eq_int(cache_index_touch("a-1", &hit), APP_OK, "2.1 touch 命中不报错");
    t_eq_int(hit, 1, "2.2 命中标记正确");
    t_eq_int(cache_index_touch("zzz", &hit), APP_OK, "2.3 未命中不是错误");
    t_eq_int(hit, 0, "2.4 未命中标记正确");
    t_eq_int(cache_index_touch("a-1", NULL), APP_ERR_INVALID_ARG, "2.5 空输出指针拒绝");
}

static void test_lru_order(void)
{
    attach();
    (void)cache_index_admit("a", 1000); /* 最老 */
    (void)cache_index_admit("b", 1000);
    (void)cache_index_admit("c", 1000);

    char victims[8][APP_CACHE_ID_MAX];
    t_eq_int(cache_index_evict_plan(1000, 0, victims, 8), 1, "3.1 需 1000 字节只需淘汰 1 条");
    t_eq_str(victims[0], "a", "3.2 首选最久未用的 a");

    /* 触碰 a，它变成最新，此时最老应是 b */
    bool hit = false;
    (void)cache_index_touch("a", &hit);
    t_eq_int(cache_index_evict_plan(1000, 0, victims, 8), 1, "3.3 计划条数仍为 1");
    t_eq_str(victims[0], "b", "3.4 触碰后 a 不再是首选（LRU 生效）");

    /* 需要腾 2500 → 淘汰三条，顺序 c → a → b */
    (void)cache_index_touch("b", &hit);
    t_eq_int(cache_index_evict_plan(2500, 0, victims, 8), 3, "3.5 需 2500 字节要淘汰 3 条");
    t_eq_str(victims[0], "c", "3.6 第一条仍是最老");
    t_eq_str(victims[1], "a", "3.7 第二条次老");
    t_eq_str(victims[2], "b", "3.8 最后一条是最新的");

    /* 计划不改状态：真正的删除由调用方按计划执行后回写 */
    t_eq_int(cache_index_count(), 3, "3.9 evict_plan 不修改索引（计划与执行分离）");
}

/** 启动扫描灌进来的 mtime 与运行期序号必须在同一单调空间 */
static void test_boot_scan_order(void)
{
    attach();

    /* 模拟启动扫描：三张旧图，mtime 递增 */
    (void)cache_index_admit_at("old-1", 100, 1700000000ULL);
    (void)cache_index_admit_at("old-2", 100, 1700000100ULL);
    (void)cache_index_admit_at("old-3", 100, 1700000200ULL);

    /* 运行期新落一张：它必须比所有 mtime 都「新」 */
    (void)cache_index_admit("fresh", 100);

    char victims[8][APP_CACHE_ID_MAX];
    t_eq_int(cache_index_evict_plan(100, 0, victims, 8), 1, "4.1 只需淘汰一条");
    t_eq_str(victims[0], "old-1", "4.2 淘汰的是 mtime 最老的，不是刚下的新图");

    /* 触碰新图不应改变结论；触碰 old-3 后它也不该被优先淘汰 */
    bool hit = false;
    (void)cache_index_touch("old-2", &hit);
    t_eq_int(cache_index_evict_plan(300, 0, victims, 8), 3, "4.3 腾 300 字节需淘汰三条");
    t_eq_str(victims[0], "old-1", "4.4 仍然从最老开始");
    t_eq_str(victims[1], "old-3", "4.5 其次是最久未触碰的 old-3");
    t_eq_str(victims[2], "fresh", "4.6 刚下的新图排在最后（只淘汰了三条，它侥幸留下）");

    /* 全腾：刚被 touch 的 old-2 反而是最后一个 */
    t_eq_int(cache_index_evict_plan(400, 0, victims, 8), 4, "4.7 全腾需要四条");
    t_eq_str(victims[3], "old-2", "4.8 刚触碰过的 old-2 最后淘汰");
}

static void test_pin_protects(void)
{
    attach();
    (void)cache_index_admit("cur", 5000); /* 当前展示 */
    (void)cache_index_admit("old-1", 1000);
    (void)cache_index_admit("old-2", 1000);

    t_eq_int(cache_index_pin("cur", true), APP_OK, "5.1 钉住当前展示照片");
    t_eq_int((long)cache_index_pinned_bytes(), 5000, "5.2 pinned 字节统计正确");

    char victims[8][APP_CACHE_ID_MAX];
    t_eq_int(cache_index_evict_plan(2000, 0, victims, 8), 2, "5.3 需要 2000 字节");
    t_eq_str(victims[0], "old-1", "5.4 先淘汰旧图");
    t_eq_str(victims[1], "old-2", "5.5 再淘汰旧图");

    /* 计划是计划，执行是执行：调用方落盘删除后才回写索引 */
    (void)cache_index_drop(victims[0]);
    (void)cache_index_drop(victims[1]);

    /* 剩下的全是 pinned → 淘汰不出来 */
    t_eq_int(cache_index_evict_plan(1000, 0, victims, 8), APP_ERR_NO_SPACE,
             "5.6 只剩 pinned 时返回 NO_SPACE（调用方须拒绝下载）");

    /* 张数阈值到了也得能腾：pinned 依然不能被选中 */
    t_eq_int(cache_index_evict_plan(0, 1, victims, 8), APP_ERR_NO_SPACE,
             "5.7 张数阈值同样绕不开 pinned");

    t_eq_int(cache_index_pin("cur", false), APP_OK, "5.8 解钉");
    t_eq_int((long)cache_index_pinned_bytes(), 0, "5.9 解钉后 pinned 字节归零");
    t_eq_int(cache_index_evict_plan(1000, 0, victims, 8), 1, "5.10 解钉后可正常淘汰");

    t_eq_int(cache_index_pin("cur", true), APP_OK, "5.11 再钉住");
    cache_index_clear_pins();
    t_eq_int((long)cache_index_pinned_bytes(), 0, "5.12 clear_pins 一次解钉全部");

    t_eq_int(cache_index_pin("nope", true), APP_ERR_NOT_FOUND, "5.13 钉不存在的条目 → NOT_FOUND");
}

static void test_capacity_and_drop(void)
{
    attach();
    for (uint32_t i = 0; i < SLOTS; i++) {
        char id[16];
        snprintf(id, sizeof(id), "id-%02u", (unsigned)i);
        const app_err_t err = cache_index_admit(id, 100);
        if (err != APP_OK) {
            t_true(0, "6.1 索引容量内全部登记成功");
            return;
        }
    }
    t_eq_int(cache_index_count(), (long)SLOTS, "6.1 索引可填满");

    /* 满了必须明确失败，而不是偷偷淘汰（淘汰时机由调用方按空间预算决定） */
    t_eq_int(cache_index_admit("overflow", 100), APP_ERR_NO_SPACE, "6.2 满时返回 NO_SPACE");

    t_eq_int(cache_index_drop("id-00"), APP_OK, "6.3 删除一条");
    t_eq_int(cache_index_count(), (long)SLOTS - 1, "6.4 计数减一");
    t_eq_int(cache_index_admit("overflow", 100), APP_OK, "6.5 腾出槽位后可登记");
    t_eq_int(cache_index_drop("id-00"), APP_ERR_NOT_FOUND, "6.6 重复删除 → NOT_FOUND");

    /* reset 之后槽位还在，只是清空 */
    cache_index_reset();
    t_eq_int(cache_index_count(), 0, "6.7 reset 清空");
    t_eq_int(cache_index_capacity(), (long)SLOTS, "6.8 reset 不改变容量");
}

static void test_thresholds(void)
{
    attach();
    (void)cache_index_admit("a", 100);
    (void)cache_index_admit("b", 100);
    (void)cache_index_admit("c", 100);

    char victims[4][APP_CACHE_ID_MAX];
    t_eq_int(cache_index_evict_plan(0, 0, victims, 4), 0, "7.1 不需要空间时不淘汰");
    t_eq_int(cache_index_evict_plan(100, 0, victims, 1), 1, "7.2 max_ids 限制生效");
    t_eq_int(cache_index_evict_plan(100, 0, NULL, 4), APP_ERR_INVALID_ARG, "7.3 输出缓冲为空 → INVALID_ARG");

    /* 只要名额不要字节：超张数时按 LRU 腾名额 */
    t_eq_int(cache_index_evict_plan(0, 2, victims, 4), 2, "7.4 只要名额时腾两条");
    t_eq_str(victims[0], "a", "7.5 第一条最老");
    t_eq_str(victims[1], "b", "7.6 第二条次老");

    /* 名额要得比 max_ids 多 → 明确报「腾不出来」，不许返回一个「差不多」的数字 */
    t_eq_int(cache_index_evict_plan(0, 5, victims, 4), APP_ERR_NO_SPACE, "7.7 名额超过 max_ids → NO_SPACE");
}

static void test_oldest(void)
{
    attach();
    uint64_t key = 0;
    t_eq_int(cache_index_oldest_unpinned(&key), -1, "8.1 空表没有最旧项");

    (void)cache_index_admit_at("old", 10, 500);
    (void)cache_index_admit_at("new", 10, 900);
    t_eq_int(cache_index_oldest_unpinned(&key), cache_index_find("old"), "8.2 找到最旧的下标");
    t_eq_int((long)key, 500, "8.3 回填它的时间键");

    (void)cache_index_pin("old", true);
    t_eq_int(cache_index_oldest_unpinned(&key), cache_index_find("new"), "8.4 pinned 不参与最旧项");
    t_eq_int((long)key, 900, "8.5 时间键随之更新");

    t_eq_int(cache_index_oldest_unpinned(NULL), cache_index_find("new"), "8.6 输出指针可为空");
}

int main(void)
{
    t_begin("cache_index");
    test_attach();
    test_admit_lookup();
    test_touch();
    test_lru_order();
    test_boot_scan_order();
    test_pin_protects();
    test_capacity_and_drop();
    test_thresholds();
    test_oldest();
    return t_summary();
}
