/**
 * lv_mem_psram.c — 把 LVGL 的对象/样式堆从内部 RAM 的静态数组搬到 PSRAM。
 *
 * 为什么需要这个文件（docs/architecture/语音开启-内存腾挪方案.md §10.5、§12）：
 *
 * LVGL 默认走 builtin 分配器，`LV_MEM_SIZE=65536` 在 `lv_mem_core_builtin.c` 里
 * 是一个 `static MEM_UNIT work_mem_int[16384]` —— **64KB 常驻 .bss**。它开机就占，
 * 而且不分「已绑定 / 未绑定」态：运行期判定语音开关也躲不开它。
 *
 * 实测代价（2026-12-10，elf=278a9b8aa）：语音进固件后静态 DIRAM 到 69.08%，
 * 未绑定态（BLE 还要 35KB）连 photo 的 12KB 连续栈都拿不到，而稳态内部 RAM
 * 只剩 1.6KB。把这块 64KB 整个搬进 PSRAM，一次给出 64KB 内部 RAM，且**不碰
 * Wi-Fi/lwIP 缓冲**——`sdkconfig.defaults:94-97` 那条「每包过 DMA、落 PSRAM 会引入
 * 不确定时延」的既有决策因此不用推翻。
 *
 * 接口由 LVGL 公开头 `include/lvgl/stdlib/lv_mem.h` 声明，custom 模式要求外部提供
 * 全部 9 个符号。**不能加 static，也不要改签名**——LVGL 在别的编译单元调用它们。
 *
 * 权衡（已接受）：LVGL 对象与样式从 PSRAM 访问比内部 RAM 慢，需实测 30fps 与控件
 * 无缺。注意 draw buffer 本来就在 PSRAM（`buff_spiram=1`），所以像素通路没有变化，
 * 变的只是控件树的元数据。
 */
#include <string.h>

#include "esp_heap_caps.h"
#include "lvgl.h"

#include "app_core.h"

static const char *TAG = "lv_mem";

/* PSRAM 优先；PSRAM 真的拿不到时回退内部 RAM。
 *
 * 回退**必须打日志**：LVGL 池满是一种静默失败——`lv_label_set_text` 照样返回，
 * 对象照建、圆角矩形照画，只是文字不上屏，表现成「框都在、一个字也没有」。
 * 如果这里悄悄回退，内部 RAM 又被吃掉 64KB 这件事将完全无迹可寻，只剩屏上一片
 * 空 label 去猜。宁可多一条 ERROR。 */
#define LV_MEM_CAPS_PSRAM  (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define LV_MEM_CAPS_INTERNAL (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

void lv_mem_init(void)
{
    /* custom 分配器没有池要初始化：堆由 ESP-IDF heap 组件在启动时建好 */
}

void lv_mem_deinit(void)
{
    /* 没有自有池可拆；已分配对象由 LVGL 自己逐个释放 */
}

/* 「池」概念只对 builtin/clib 有意义。custom 下每次分配都直接问 heap，
 * 没有可登记的池；返回 NULL 表示「没有池句柄」，LVGL 不会拿它解引用。
 * 若将来真要预分配一块连续区，在这里返回它并让 malloc 优先切分即可。 */
lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    (void)mem;
    (void)bytes;
    return NULL;
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    (void)pool;
}

void *lv_malloc_core(size_t size)
{
    void *p = heap_caps_malloc(size, LV_MEM_CAPS_PSRAM);
    if (p != NULL) {
        return p;
    }

    p = heap_caps_malloc(size, LV_MEM_CAPS_INTERNAL);
    if (p != NULL) {
        APP_LOGE(TAG, "fallback_internal", "size=%u psram_free=%u",
                 (unsigned)size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return p;
    }

    APP_LOGE(TAG, "oom", "size=%u psram_free=%u internal_free=%u",
             (unsigned)size,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return NULL;
}

void lv_free_core(void *p)
{
    /* heap_caps_free 按块头判断 caps，PSRAM/内部 RAM 的指针都能正确归还 */
    heap_caps_free(p);
}

void *lv_realloc_core(void *p, size_t new_size)
{
    if (p == NULL) {
        return lv_malloc_core(new_size);
    }
    if (new_size == 0U) {
        lv_free_core(p);
        return NULL;
    }

    /* 先试着在 PSRAM 里重分配。heap_caps_realloc 对不在目标 caps 里的旧指针
     * 会「新分配 + 拷贝 + 释放」——正好把早期回退到内部 RAM 的块搬回 PSRAM，
     * 不会让它永久占着内部 RAM。 */
    void *np = heap_caps_realloc(p, new_size, LV_MEM_CAPS_PSRAM);
    if (np != NULL) {
        return np;
    }

    np = heap_caps_realloc(p, new_size, LV_MEM_CAPS_INTERNAL);
    if (np == NULL) {
        APP_LOGE(TAG, "realloc_fail", "new=%u psram_free=%u", (unsigned)new_size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
    return np;
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    if (mon_p == NULL) {
        return;
    }
    memset(mon_p, 0, sizeof(*mon_p));

    /* 口径说明（重要，别按旧读数解读）：
     * 迁移后 LVGL 与 PSRAM 上其它消费者（照片缓存、voice_rec、AFE 的
     * MORE_PSRAM 块）共用同一个堆，**没有「LVGL 独占用量」这个东西**。
     * 这里填的是 PSRAM 全局余量：能回答「还有内存吗、最大连续块多大」，
     * 不能回答「LVGL 自己用了多少」。所以 app_display 的 lvgl_heap 日志
     * 也一并改了措辞，避免拿 total=16MB 去误判池大小。 */
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_SPIRAM);

    mon_p->total_size        = info.total_free_bytes + info.total_allocated_bytes;
    mon_p->free_size         = info.total_free_bytes;
    mon_p->free_biggest_size = info.largest_free_block;
    mon_p->free_cnt          = info.free_blocks;
    mon_p->used_cnt          = info.allocated_blocks;

    if (mon_p->total_size > 0U) {
        mon_p->used_pct = (uint8_t)(((mon_p->total_size - mon_p->free_size) * 100U) /
                                    mon_p->total_size);
    }
    /* 碎片率：剩余里有很大一块 vs 只剩碎渣。free_size 为 0 时按 100% 记 */
    if (mon_p->free_size > 0U) {
        mon_p->frag_pct =
            (uint8_t)(100U - (mon_p->free_biggest_size * 100U) / mon_p->free_size);
    } else {
        mon_p->frag_pct = 100U;
    }
}

lv_result_t lv_mem_test_core(void)
{
    /* 没有自有池可校验。真正的完整性检查由 heap 组件在下次分配时做；
     * 这里无条件 OK，是为了不让 LV_ASSERT_MEM_INTEGRITY 在正常路径上误报。 */
    return LV_RESULT_OK;
}
