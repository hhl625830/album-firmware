/**
 * app_buf.c — 大块静态缓冲池实现（开机一次分配，运行期零分配零释放）
 *
 * 全文只有一处 heap_caps_malloc，就在 app_buf_init() 里。
 * 运行期任何函数都不出现 malloc/free/heap_caps_* —— 这是实时域能安全调它的前提。
 */
#include "app_buf.h"

#include <inttypes.h>

#include "esp_heap_caps.h"

#include "app_log.h"

static const char *TAG = "app_core";

/*
 * 只保留一个静态指针 + 容量，不做指针表：
 * 需要第二块大缓冲时应当先问「为什么两轮录音会重叠」，
 * 那是状态机缺陷，加缓冲只会把它藏起来。
 */
static uint8_t *s_voice_rec;
static size_t   s_voice_rec_cap;
static size_t   s_voice_rec_used;
static bool     s_ready;

app_err_t app_buf_init(void)
{
    if (s_ready) {
        return APP_OK;
    }
    if (s_voice_rec != NULL) {
        /* 半初始化状态（上次分配成功但没走完）：按失败重来，不要带着脏状态返回 */
        s_ready = false;
        s_voice_rec_cap = 0;
        s_voice_rec_used = 0;
    }

    /* MALLOC_CAP_SPIRAM：320KiB 从内部 SRAM 拿会把 LVGL 的 2 帧缓冲挤出局。
     * 录音是顺序读写、无随机访问，PSRAM 的带宽完全够（16kHz×2B = 32KB/s）。 */
    s_voice_rec = (uint8_t *)heap_caps_malloc(APP_BUF_VOICE_REC_BYTES, MALLOC_CAP_SPIRAM);
    if (s_voice_rec == NULL) {
        /* 这条日志本身要能回答「还剩多少」—— 否则现场只能看到一句 no_mem，
         * 分不清是被图片解码占满还是 PSRAM 没初始化 */
        APP_LOGE(TAG, "buf_alloc_fail", "want=%" PRIu32 " spiram_free=%" PRIu32 " internal_free=%" PRIu32,
                 (uint32_t)APP_BUF_VOICE_REC_BYTES,
                 (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return APP_ERR_NO_MEM;
    }

    s_voice_rec_cap = APP_BUF_VOICE_REC_BYTES;
    s_voice_rec_used = 0;
    s_ready = true;

    APP_LOGI(TAG, "buf_ok", "voice_rec=%" PRIu32 " spiram_free=%" PRIu32,
             (uint32_t)s_voice_rec_cap,
             (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return APP_OK;
}

uint8_t *app_buf_voice_rec(size_t *out_cap)
{
    if (!s_ready || s_voice_rec == NULL) {
        if (out_cap != NULL) {
            *out_cap = 0;
        }
        return NULL;
    }
    if (out_cap != NULL) {
        *out_cap = s_voice_rec_cap;
    }
    return s_voice_rec;
}

void app_buf_voice_rec_reset(void)
{
    s_voice_rec_used = 0;
}

app_err_t app_buf_voice_rec_commit(size_t used)
{
    if (!s_ready || used > s_voice_rec_cap) {
        return APP_ERR_INVALID_ARG;
    }
    s_voice_rec_used = used;
    return APP_OK;
}

size_t app_buf_voice_rec_used(void)
{
    return s_voice_rec_used;
}

bool app_buf_ready(void)
{
    return s_ready;
}
