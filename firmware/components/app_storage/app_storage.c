/**
 * app_storage.c — SD 挂载与缓存平面装配（见 app_storage.h / cache_fs.h）
 *
 * 本文件只做三件事：
 *   1. 用 BSP 的 `fs_sdcard` 设备把卡挂上（引脚、4-bit、供电全在 board_devices.yaml 里，
 *      固件不重复写一遍 —— 复制一遍引脚表就是给将来埋一个「改板忘改这里」的雷）；
 *   2. 从 PSRAM 取索引槽位，交给 cache_fs 初始化；
 *   3. 把 cache_* 请求转发下去，并把统计写进运行态快照。
 *
 * 缓存策略（淘汰顺序、双阈值、原子 rename、启动重建）一律在 cache_fs/cache_index 里，
 * 这里不许有第二套判断 —— 两处判断迟早给出不同答案，而掉电之后没人能说清谁对。
 */
#include "app_storage.h"

#include <stdio.h>
#include <string.h>

#include "esp_board_device.h"
#include "esp_vfs_fat.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_heap_caps.h"

/* 板级设备是否编进来由 `idf.py gen-bmgr-config -b esp32_s31_korvo1` 生成的 Kconfig 决定。
 * 没生成时 fs_fat 设备根本不存在，连头文件都不在 include 路径上 —— 所以这里必须
 * 条件编译，而不是让整机因为「SD 没配」编不过去：不用 SD 的功能（显示、语音）不该被它拖住。 */
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
#include "dev_fs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#include "app_core.h"
#include "cache_fs.h"

static const char *TAG = "app_storage";

#define CACHE_DIR_NAME "cache"

static bool                 s_mounted;
static cache_index_entry_t *s_slots;
/* BSP 给的挂载点（如 "/sdcard"）。剩余空间只能靠 FAT 自己的 API 问，
 * 见 cache_stats() 里为什么不用 statvfs */
static char                 s_mount_point[32];


/** 索引统计 + SD 剩余空间写进运行态（遥测与 UI 都靠它，别让它们各自去问 SD） */
static void publish_stats(void)
{
    uint16_t count = 0;
    uint32_t bytes = 0;
    uint32_t free_b = 0;

    if (!s_mounted || cache_stats(&count, &bytes, &free_b) != APP_OK) {
        (void)app_state_set_storage(s_mounted, 0, 0, 0);
        return;
    }
    (void)app_state_set_storage(true, count, bytes, free_b);
}

app_err_t storage_mount(void)
{
    if (s_mounted) {
        return APP_OK; /* 幂等：上层重试路径会反复调 */
    }

    char root[CFS_ROOT_MAX] = { 0 }; /* 挂载点 + /cache，由 BSP 的 mount_point 拼出来 */

#if !CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
    /* 板级设备表还没有生成：这一步属于 M0 bring-up（与本文件无关，也无需改代码） */
    APP_LOGW(TAG, "sd_not_configured", "hint=idf.py gen-bmgr-config -b esp32_s31_korvo1");
    (void)app_state_set_storage(false, 0, 0, 0);
    return APP_ERR_NOT_SUPPORTED;
#else
    const esp_err_t derr = esp_board_device_init(ESP_BOARD_DEVICE_NAME_FS_SDCARD);
    if (derr != ESP_OK) {
        /* 真机实测（V1.1 + 16GB 卡）：BSP 返回 -1 只代表「没挂上」，两种成因必须分开看 ——
         * 卡无应答（没插 / 供电 / 走线）与卡在但**不是 FAT32**（f_mount 返回 FR_NO_FILESYSTEM=13，
         * 日志里是 "failed to mount card (13)"）。后者换卡或格成 FAT32 即可，前者是硬件问题。 */
        APP_LOGW(TAG, "sd_init_fail", "err=%d hint=no_card_or_not_fat32", (int)derr);
        (void)app_state_set_storage(false, 0, 0, 0);
        return APP_ERR_MOUNT;
    }

    dev_fs_fat_handle_t *h = NULL;
    if (esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_FS_SDCARD, (void **)&h) != ESP_OK ||
        h == NULL || h->mount_point == NULL) {
        APP_LOGW(TAG, "sd_handle_fail", "stage=handle");
        (void)app_state_set_storage(false, 0, 0, 0);
        return APP_ERR_MOUNT;
    }

    const int n = snprintf(root, sizeof(root), "%s/%s", h->mount_point, CACHE_DIR_NAME);
    if (n <= 0 || (size_t)n >= sizeof(root)) {
        APP_LOGE(TAG, "root_fail", "mount=%s", h->mount_point);
        return APP_ERR_INVALID_ARG;
    }
    snprintf(s_mount_point, sizeof(s_mount_point), "%s", h->mount_point);
#endif /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */

    /* 索引槽位：2048 × 64B = 128KB，只能从 PSRAM 一次性取。
     * 放 BSS 会直接挤掉 LVGL 的绘制缓冲与 TLS 握手缓冲，而那两块是运行期必须的 */
    if (s_slots == NULL) {
        s_slots = heap_caps_calloc(APP_CACHE_SLOTS_MAX, sizeof(cache_index_entry_t), MALLOC_CAP_SPIRAM);
        if (s_slots == NULL) {
            APP_LOGE(TAG, "slots_fail", "want=%u",
                     (unsigned)(APP_CACHE_SLOTS_MAX * sizeof(cache_index_entry_t)));
            return APP_ERR_NO_MEM;
        }
    }

    const cfs_cfg_t cfg = {
        .root = root,
        .slots = s_slots,
        .slots_cap = APP_CACHE_SLOTS_MAX,
        .budget_items = APP_CACHE_BUDGET_ITEMS,
        .budget_bytes = APP_CACHE_BUDGET_BYTES,
    };
    const app_err_t ierr = cfs_init(&cfg);
    if (ierr != APP_OK) {
        APP_LOGE(TAG, "cache_init_fail", "root=%s err=%d", root, (int)ierr);
        return ierr;
    }

    /* 启动扫描：清掉掉电残留的 .part、删陌生文件、按 mtime 还原 LRU 顺序。
     * 扫描失败不否决挂载 —— 卡是能用的，最坏情况是索引不全（重下一遍即可），
     * 而拒绝挂载会让整机连缓存都没有 */
    cfs_scan_report_t rep = { 0 };
    const app_err_t serr = cfs_scan(&rep);
    if (serr != APP_OK) {
        APP_LOGW(TAG, "scan_fail", "err=%d", (int)serr);
    }

    s_mounted = true;
    publish_stats();

    APP_LOGI(TAG, "mounted",
             "root=%s admitted=%u part=%u junk=%u evicted=%u bytes=%u trunc=%d",
             root, (unsigned)rep.admitted, (unsigned)rep.part_removed, (unsigned)rep.junk_removed,
             (unsigned)rep.evicted, (unsigned)rep.bytes, (int)rep.truncated);
    return APP_OK;
}

bool storage_is_mounted(void)
{
    return s_mounted;
}

/* ------------------------------------------------------------------ 转发 */

app_err_t cache_put_part(const char *asset_id, const char *layer,
                         uint32_t offset, const void *data, size_t len)
{
    if (!s_mounted) {
        /* 明确是「没有存储」而不是「参数错」：上层据此降级（不 ack），而不是把命令丢掉 */
        return APP_ERR_MOUNT;
    }
    return cfs_put_part(asset_id, layer, offset, data, len);
}

app_err_t cache_part_size(const char *asset_id, const char *layer, uint32_t *out_bytes)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    return cfs_part_size(asset_id, layer, out_bytes);
}

app_err_t cache_commit(const char *asset_id, const char *layer, size_t total_bytes)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    return cfs_commit(asset_id, layer, total_bytes);
}

app_err_t cache_load(const char *asset_id, const char *layer,
                     void *buf, size_t cap, size_t *out_len)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    return cfs_read(asset_id, layer, buf, cap, out_len);
}

app_err_t cache_path(const char *asset_id, const char *layer, char *out, size_t cap)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    return cfs_path(asset_id, layer, false, out, cap);
}

app_err_t cache_discard(const char *asset_id, const char *layer)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    return cfs_discard(asset_id, layer);
}

app_err_t cache_has(const char *asset_id, const char *layer, bool *out)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    return cfs_has(asset_id, layer, out);
}

app_err_t cache_lru_evict(size_t need_bytes, size_t *freed_bytes)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    const app_err_t err = cfs_make_room(need_bytes, freed_bytes);
    if (err == APP_OK) {
        publish_stats();
    }
    return err;
}

app_err_t cache_purge_household(void)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    const app_err_t err = cfs_purge();
    publish_stats();
    APP_LOGI(TAG, "purged", "err=%d", (int)err);
    return err;
}

app_err_t cache_stats(uint16_t *count, uint32_t *bytes, uint32_t *free_bytes)
{
    if (!s_mounted) {
        return APP_ERR_MOUNT;
    }
    /* count / bytes 由索引给，问 cfs_stats 时**不要**让它去算空闲：
     * 它内部用 POSIX statvfs，而在 IDF 的 FAT VFS 上 statvfs 实测返回 ENOSYS
     * （err=-103）—— 结果就是 reserve 永远判「不能落盘」，命令链卡在第一步，
     * 屏幕只显示旧图，日志里只有一条 poll accepted 反复出现。
     * 空闲空间改用 FATFS 自己的 esp_vfs_fat_info()，这是 IDF 上唯一可靠的口径。 */
    const app_err_t err = cfs_stats(count, bytes, NULL);
    if (err != APP_OK) {
        APP_LOGW(TAG, "stats_fail", "err=%d", (int)err);
        return err;
    }

    if (free_bytes != NULL) {
        uint64_t total_b = 0;
        uint64_t free_b = 0;
        if (s_mount_point[0] != '\0' &&
            esp_vfs_fat_info(s_mount_point, &total_b, &free_b) == ESP_OK) {
            *free_bytes = (free_b > UINT32_MAX) ? UINT32_MAX : (uint32_t)free_b;
        } else {
            /* 问不出来时**不能**报 0：0 会让 reserve 判「空间不足」→ 淘汰 → 仍不足 → 致命失败，
             * 于是一张照片被 ack 掉再也回不来。宁可放行，真写不下时 cfs_put_part 会返回 NO_SPACE */
            *free_bytes = UINT32_MAX;
            APP_LOGW(TAG, "free_unknown", "mount=%s", s_mount_point);
        }
    }

    /* 顺手刷新运行态：SD 剩余空间只有这里知道，别让遥测去猜 */
    (void)app_state_set_storage(true, (count != NULL) ? *count : 0,
                                (bytes != NULL) ? *bytes : 0,
                                (free_bytes != NULL) ? *free_bytes : 0);
    return APP_OK;
}
