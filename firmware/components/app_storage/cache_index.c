/**
 * cache_index.c — 缓存索引与淘汰决策（见 cache_index.h）
 */
#include "cache_index.h"

#include <string.h>

static cache_index_entry_t *s_slots;   /* 由 cache_index_attach() 绑定的外部槽位 */
static size_t               s_cap;
static uint64_t             s_seq;     /* 运行期时间键，永远高于已出现过的 used_at */

static bool ready(void)
{
    return s_slots != NULL && s_cap > 0;
}

/* 只挡空指针与超长：uuid 形状由 cache_fs 在落盘路径那里校验，
 * 这里再做一遍只会让两处规则慢慢漂开 */
static bool id_valid(const char *id)
{
    if (id == NULL) {
        return false;
    }
    const size_t n = strlen(id);
    return n > 0 && n < APP_CACHE_ID_MAX;
}

/* 保证下一次自增的时间键严格大于本次写入的值 */
static void bump_seq(uint64_t used_at)
{
    if (used_at > s_seq) {
        s_seq = used_at;
    }
}

app_err_t cache_index_attach(cache_index_entry_t *slots, size_t cap)
{
    if (slots == NULL || cap < APP_CACHE_SLOTS_MIN || cap > APP_CACHE_SLOTS_MAX) {
        return APP_ERR_INVALID_ARG;
    }
    s_slots = slots;
    s_cap = cap;
    s_seq = 0;
    memset(s_slots, 0, s_cap * sizeof(*s_slots));
    return APP_OK;
}

size_t cache_index_capacity(void)
{
    return ready() ? s_cap : 0;
}

void cache_index_reset(void)
{
    if (!ready()) {
        return;
    }
    memset(s_slots, 0, s_cap * sizeof(*s_slots));
    s_seq = 0;
}

int cache_index_find(const char *asset_id)
{
    if (!ready() || !id_valid(asset_id)) {
        return -1;
    }
    for (size_t i = 0; i < s_cap; i++) {
        if (s_slots[i].used && strcmp(s_slots[i].asset_id, asset_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

uint32_t cache_index_size(const char *asset_id)
{
    const int idx = cache_index_find(asset_id);
    return (idx < 0) ? 0 : s_slots[idx].bytes;
}

app_err_t cache_index_admit_at(const char *asset_id, uint32_t bytes, uint64_t used_at)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    if (!id_valid(asset_id)) {
        return APP_ERR_INVALID_ARG;
    }

    const int hit = cache_index_find(asset_id);
    if (hit >= 0) {
        s_slots[hit].bytes = bytes; /* 重下后大小可能变（不同质量），以最新为准 */
        s_slots[hit].used_at = used_at;
        bump_seq(used_at);
        return APP_OK;
    }

    for (size_t i = 0; i < s_cap; i++) {
        if (!s_slots[i].used) {
            memcpy(s_slots[i].asset_id, asset_id, strlen(asset_id) + 1U);
            s_slots[i].bytes = bytes;
            s_slots[i].used_at = used_at;
            s_slots[i].used = true;
            s_slots[i].pinned = false;
            bump_seq(used_at);
            return APP_OK;
        }
    }

    return APP_ERR_NO_SPACE;
}

app_err_t cache_index_admit(const char *asset_id, uint32_t bytes)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    return cache_index_admit_at(asset_id, bytes, ++s_seq);
}

app_err_t cache_index_touch_at(const char *asset_id, uint64_t used_at, bool *hit)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    if (!id_valid(asset_id) || hit == NULL) {
        return APP_ERR_INVALID_ARG;
    }

    const int idx = cache_index_find(asset_id);
    if (idx < 0) {
        *hit = false;
        return APP_OK;
    }

    s_slots[idx].used_at = used_at;
    bump_seq(used_at);
    *hit = true;
    return APP_OK;
}

app_err_t cache_index_touch(const char *asset_id, bool *hit)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    if (!id_valid(asset_id) || hit == NULL) {
        return APP_ERR_INVALID_ARG;
    }
    return cache_index_touch_at(asset_id, ++s_seq, hit);
}

app_err_t cache_index_pin(const char *asset_id, bool pinned)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    if (!id_valid(asset_id)) {
        return APP_ERR_INVALID_ARG;
    }
    const int idx = cache_index_find(asset_id);
    if (idx < 0) {
        return APP_ERR_NOT_FOUND;
    }
    s_slots[idx].pinned = pinned;
    return APP_OK;
}

void cache_index_clear_pins(void)
{
    if (!ready()) {
        return;
    }
    for (size_t i = 0; i < s_cap; i++) {
        s_slots[i].pinned = false;
    }
}

app_err_t cache_index_drop(const char *asset_id)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    if (!id_valid(asset_id)) {
        return APP_ERR_INVALID_ARG;
    }
    const int idx = cache_index_find(asset_id);
    if (idx < 0) {
        return APP_ERR_NOT_FOUND;
    }
    memset(&s_slots[idx], 0, sizeof(s_slots[idx]));
    return APP_OK;
}

size_t cache_index_count(void)
{
    if (!ready()) {
        return 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < s_cap; i++) {
        if (s_slots[i].used) {
            n++;
        }
    }
    return n;
}

uint32_t cache_index_bytes(void)
{
    if (!ready()) {
        return 0;
    }
    uint32_t sum = 0;
    for (size_t i = 0; i < s_cap; i++) {
        if (s_slots[i].used) {
            sum += s_slots[i].bytes;
        }
    }
    return sum;
}

uint32_t cache_index_pinned_bytes(void)
{
    if (!ready()) {
        return 0;
    }
    uint32_t sum = 0;
    for (size_t i = 0; i < s_cap; i++) {
        if (s_slots[i].used && s_slots[i].pinned) {
            sum += s_slots[i].bytes;
        }
    }
    return sum;
}

/* ------------------------------------------------------- 浏览快照（只读） */

/**
 * 浏览顺序的严格弱序：used_at 倒序（最新在前），并列时 asset_id 升序。
 *
 * 并列绝不能用「槽位下标」当次级键：槽位会被重复利用（淘汰后新图入住同一格），
 * 于是同一张照片的位次会在一次淘汰之后突然改变 —— 表现是「滑一下跳过了两张」，
 * 而且只在缓存满了以后才出现。用 asset_id 是稳定的：只取决于照片本身。
 */
static bool browse_before(const cache_index_entry_t *a, const cache_index_entry_t *b)
{
    if (a->used_at != b->used_at) {
        return a->used_at > b->used_at;
    }
    return strcmp(a->asset_id, b->asset_id) < 0;
}

int cache_index_rank(const char *asset_id)
{
    if (!ready() || !id_valid(asset_id)) {
        return -1;
    }
    const int self = cache_index_find(asset_id);
    if (self < 0) {
        return -1;
    }
    /* 位次 = 严格排在它前面的条目数。O(n) 单趟，不构造任何中间结构 ——
     * 这个函数每次滑动只调一次，而中间结构（排序副本）要 80KB，放不下。 */
    int rank = 0;
    for (size_t i = 0; i < s_cap; i++) {
        const cache_index_entry_t *e = &s_slots[i];
        if (!e->used || (int)i == self) {
            continue;
        }
        if (browse_before(e, &s_slots[self])) {
            rank++;
        }
    }
    return rank;
}

/**
 * 第 ordinal 位（0 = 最新）。
 *
 * 用「逐趟取下一个更大的元素」的选择法，而不是先排序再取：排序要一份 n 条的副本
 * （2000 × 64B ≈ 128KB，正是索引本身从 PSRAM 抠出来的量），为一次滑动不值得。
 * 代价是 O(n·ordinal)：ordinal 是**当前照片的位次 ±1**，用户滑到很深处才会到千位，
 * 而那一次多花十几毫秒在 photo 任务的串行路径上完全可接受（屏幕此刻显示着上一张）。
 */
app_err_t cache_index_asset_at(uint16_t ordinal, char *out, size_t cap)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    if (out == NULL || cap == 0U) {
        return APP_ERR_INVALID_ARG;
    }

    const cache_index_entry_t *prev = NULL; /* 上一趟选出的元素，下一趟必须严格排在它之后 */
    for (uint32_t k = 0; k <= (uint32_t)ordinal; k++) {
        const cache_index_entry_t *best = NULL;
        for (size_t i = 0; i < s_cap; i++) {
            const cache_index_entry_t *e = &s_slots[i];
            if (!e->used) {
                continue;
            }
            if (prev != NULL && !browse_before(prev, e)) {
                continue; /* 不比上一趟的更大 → 已经用过了 */
            }
            if (best == NULL || browse_before(e, best)) {
                best = e;
            }
        }
        if (best == NULL) {
            return APP_ERR_NOT_FOUND; /* ordinal 越界：不写半截字符串 */
        }
        prev = best;
    }

    const size_t need = strlen(prev->asset_id) + 1U;
    if (need > cap) {
        return APP_ERR_INVALID_ARG;
    }
    memcpy(out, prev->asset_id, need);
    return APP_OK;
}

int cache_index_oldest_unpinned(uint64_t *out_used_at)
{
    if (!ready()) {
        return -1;
    }
    int      best = -1;
    uint64_t best_key = 0;

    for (size_t i = 0; i < s_cap; i++) {
        const cache_index_entry_t *e = &s_slots[i];
        if (!e->used || e->pinned) {
            continue;
        }
        if (best < 0 || e->used_at < best_key) {
            best = (int)i;
            best_key = e->used_at;
        }
    }
    if (best >= 0 && out_used_at != NULL) {
        *out_used_at = best_key;
    }
    return best;
}

/**
 * 不用「已选标记」位图：容量 2048 时那就是 2KB 栈，而本函数跑在只有 12KB 栈的
 * photo 任务里。改成「按 (used_at, 下标) 元组严格递增地逐个挑最小」——
 * 下标永远唯一，所以即使两张图 mtime 完全相同也不会死循环，且零额外内存。
 */
int cache_index_evict_plan(uint32_t need_bytes, uint32_t need_items,
                           char (*ids)[APP_CACHE_ID_MAX], size_t max_ids)
{
    if (!ready()) {
        return APP_ERR_INVALID_STATE;
    }
    if (ids == NULL || max_ids == 0) {
        return APP_ERR_INVALID_ARG;
    }
    if (need_bytes == 0 && need_items == 0) {
        return 0;
    }

    uint32_t freed = 0;
    size_t   n = 0;

    bool     have_last = false;
    uint64_t last_key = 0;
    size_t   last_idx = 0;

    while ((freed < need_bytes || n < need_items) && n < max_ids) {
        int      best = -1;
        uint64_t best_key = 0;
        size_t   best_idx = 0;

        for (size_t i = 0; i < s_cap; i++) {
            const cache_index_entry_t *e = &s_slots[i];
            if (!e->used || e->pinned) {
                continue;
            }
            if (have_last && (e->used_at < last_key || (e->used_at == last_key && i <= last_idx))) {
                continue;
            }
            if (best < 0 || e->used_at < best_key) {
                best = (int)i;
                best_key = e->used_at;
                best_idx = i;
            }
        }

        if (best < 0) {
            break; /* 只剩 pinned 或没有条目 */
        }

        have_last = true;
        last_key = best_key;
        last_idx = best_idx;

        freed += s_slots[best].bytes;
        memcpy(ids[n], s_slots[best].asset_id, strlen(s_slots[best].asset_id) + 1U);
        n++;
    }

    if (freed < need_bytes || n < need_items) {
        /* 用 NO_SPACE 而不是 -1：-1 与 APP_ERR_INVALID_ARG 撞值，
         * 调用方永远分不清「参数错」和「清完也不够」 */
        return APP_ERR_NO_SPACE;
    }
    return (int)n;
}
