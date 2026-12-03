/**
 * photo_view.c — JPEG → RGB565 帧缓冲（app_display 内部实现）
 *
 * 三条约束决定了这里的写法：
 *   1. **输出缓冲必须在 PSRAM 且 16 字节对齐**：解码器对 outbuf 有对齐要求，
 *      用内部 RAM 既放不下 768KB，也会把 lwIP/Wi-Fi 的堆挤干。
 *   2. **不能在持有 LVGL 锁时解码**：一张 800x480 的 JPEG 要几十到几百毫秒，
 *      锁着它渲染任务就停摆，触摸也会跟着迟滞。本模块自己不碰 LVGL。
 *   3. **失败不许重试成忙循环**：tick 是 33ms 一次，失败后若每次都重来，
 *      一张坏图会让整机看起来卡死。同一 asset 只解一次，切走再回来才重试。
 */
#include "photo_view.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_timer.h"

#include "app_core.h"
#include "app_storage.h"

static const char *TAG = "app_display";

/** 主图用 L1（800x480，与屏幕 1:1）；缩略图用 L2（320x192） */
#define PV_LAYER_MAIN  "L1"
#define PV_LAYER_THUMB "L2"
#define PV_ASSET_MAX   40 /* UUID 36 + '\0'，与 ui_model 的 asset_id 同宽 */

/* 解码器要求 outbuf 16 字节对齐 */
#define PV_ALIGN       16

/* 缩略图目标尺寸：候选条一格正好 160×96（cand_layout.h 的契约），
 * 又是 8 的整数倍，满足解码器的缩放约束（最大 1/8） */
#define PV_THUMB_W     160
#define PV_THUMB_H     96

/** L2 还没落盘时的重试间隔：photo 域一次最多预取一张，9 张约 1s 内到齐 */
#define PV_THUMB_RETRY_MS 400U

static uint8_t *s_px[2];      /* 双缓冲：解码写非当前块，渲染读当前块 */
static size_t   s_cap[2];
static int      s_active = -1; /* s_px 里哪一块是「当前画面」 */
static char     s_asset[PV_ASSET_MAX];
static bool     s_ok;          /* s_asset 是否解码成功 */
static uint16_t s_w;
static uint16_t s_h;

/** 缩略图缓存：一页几格就几槽，key 是 asset_id */
typedef struct {
    char     asset[PV_ASSET_MAX];
    uint8_t *px;
    size_t   cap;
    uint16_t w;
    uint16_t h;
    bool     tried; /* 已解过（成功或解码失败）—— 解码失败不再重试 */
    bool     ok;
    /**
     * 下一次允许「再尝试读盘」的时刻（ms）。
     *
     * L2 是 photo 域预取的：检索结果到达时缩略图还没落盘是**常态**，
     * 而不是错误。所以「文件还没下来」不能记成「这张解不出来」——
     * 否则候选条第一帧就把结论钉死，之后图到了也不会再画。
     * 但仍要退避：tick 是 33ms，不设间隔就变成每帧一次 fopen。
     */
    uint32_t next_try_ms;
    uint8_t  tries;      /* 已尝试读盘次数：用来做退避，避免「一直缺图」变成一直重绘 */
    uint32_t used;  /* 最近一次命中的序号，用来挑淘汰对象 */
} pv_thumb_t;

static pv_thumb_t s_thumbs[PV_STRIP_MAX];
static uint32_t   s_thumb_seq;

/* A09 竖屏配对：两张 L1 各占一块独立缓冲（各 800x480 ≈ 768KB，PSRAM）。
 * 与主图双缓冲分开，避免「主图正在被渲染读、配对解码又写同一块」的花屏。 */
static uint8_t *s_pair_px[2];
static size_t   s_pair_cap[2];
static uint16_t s_pair_w[2];
static uint16_t s_pair_h[2];
static char     s_pair_key[PV_ASSET_MAX * 2U + 2U];

/**
 * 解码一张内存里的 JPEG。
 *
 * 缓冲由调用方给（`*buf` / `*cap`）：容量够就原地复用，避免同一格每换一张图
 * 都 malloc/free 一次 30KB～768KB。scale_w/h 为 0 表示不缩放。
 */
static app_err_t decode_to(const uint8_t *in, size_t in_len, uint8_t **buf, size_t *cap,
                           uint16_t scale_w, uint16_t scale_h,
                           uint16_t *out_w, uint16_t *out_h)
{
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    /* LVGL 的 RGB565 是本机序 uint16_t，和 _BE 对不上：选错会整片偏色 */
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.scale.width  = scale_w;
    cfg.scale.height = scale_h;

    jpeg_dec_handle_t dec = NULL;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK || dec == NULL) {
        APP_LOGW(TAG, "photo_decode_fail", "stage=open");
        return APP_ERR_DECODE;
    }

    jpeg_dec_io_t io;
    memset(&io, 0, sizeof(io));
    io.inbuf        = (uint8_t *)in;
    io.inbuf_len    = (int)in_len;
    io.inbuf_remain = (int)in_len;

    jpeg_dec_header_info_t info;
    memset(&info, 0, sizeof(info));
    if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK || info.width == 0 ||
        info.height == 0) {
        APP_LOGW(TAG, "photo_decode_fail", "stage=header bytes=%u", (unsigned)in_len);
        (void)jpeg_dec_close(dec);
        return APP_ERR_DECODE;
    }

    int out_len = 0;
    if (jpeg_dec_get_outbuf_len(dec, &out_len) != JPEG_ERR_OK || out_len <= 0) {
        APP_LOGW(TAG, "photo_decode_fail", "stage=outlen w=%u h=%u",
                 (unsigned)info.width, (unsigned)info.height);
        (void)jpeg_dec_close(dec);
        return APP_ERR_DECODE;
    }

    if (*buf == NULL || *cap < (size_t)out_len) {
        if (*buf != NULL) {
            heap_caps_free(*buf);
            *buf = NULL;
            *cap = 0;
        }
        /* 用内部 RAM 会在解码中途 OOM：主图 768KB、缩略图 30KB，一律 PSRAM */
        uint8_t *p = heap_caps_aligned_alloc(PV_ALIGN, (size_t)out_len,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p == NULL) {
            APP_LOGW(TAG, "photo_decode_fail", "stage=alloc bytes=%u", (unsigned)out_len);
            (void)jpeg_dec_close(dec);
            return APP_ERR_NO_MEM;
        }
        *buf = p;
        *cap = (size_t)out_len;
    }

    io.outbuf   = *buf;
    io.out_size = out_len;
    const jpeg_error_t jerr = jpeg_dec_process(dec, &io);
    (void)jpeg_dec_close(dec);
    if (jerr != JPEG_ERR_OK) {
        APP_LOGW(TAG, "photo_decode_fail", "stage=process err=%d", (int)jerr);
        return APP_ERR_DECODE;
    }

    *out_w = (scale_w != 0U) ? scale_w : info.width;
    *out_h = (scale_h != 0) ? scale_h : info.height;
    return APP_OK;
}

/** 读一层的整份字节到 PSRAM。失败返回 NULL */
static uint8_t *read_layer(const char *asset_id, const char *layer, size_t *out_len)
{
    /* 先问大小：cap=0 必定 NO_SPACE，但 out_len 会回填真实字节数 —— 这样
     * 只多一次 fseek，不必为大图预留一个猜出来的尺寸 */
    uint8_t         probe = 0;
    size_t          need  = 0;
    const app_err_t perr  = cache_load(asset_id, layer, &probe, 0, &need);
    if (perr != APP_ERR_NO_SPACE || need == 0) {
        /* MOUNT / NOT_CACHED 是最常见的两条：卡没挂上，或这张还没落到该层 */
        APP_LOGW(TAG, "photo_read_fail", "stage=size layer=%s asset=%.8s err=%d need=%u",
                 layer, asset_id, (int)perr, (unsigned)need);
        return NULL;
    }

    uint8_t *buf = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        APP_LOGW(TAG, "photo_read_fail", "stage=alloc asset=%.8s need=%u",
                 asset_id, (unsigned)need);
        return NULL;
    }
    size_t          got = 0;
    const app_err_t err = cache_load(asset_id, layer, buf, need, &got);
    if (err != APP_OK || got != need) {
        APP_LOGW(TAG, "photo_read_fail", "stage=read layer=%s asset=%.8s err=%d got=%u",
                 layer, asset_id, (int)err, (unsigned)got);
        heap_caps_free(buf);
        return NULL;
    }
    *out_len = need;
    return buf;
}

app_err_t photo_view_load(const char *asset_id, photo_view_t *out)
{
    if (asset_id == NULL || out == NULL || asset_id[0] == '\0') {
        return APP_ERR_INVALID_ARG;
    }

    if (strcmp(s_asset, asset_id) == 0) {
        /* 同一张：成功就复用像素，失败就直接报错 —— tick 每 33ms 一次，
         * 在这里重试等于把一张坏图变成持续占满 CPU 的死循环 */
        if (!s_ok || s_active < 0) {
            return APP_ERR_DECODE;
        }
        out->pixels = s_px[s_active];
        out->w      = s_w;
        out->h      = s_h;
        return APP_OK;
    }

    const int64_t t0  = esp_timer_get_time();
    size_t        len = 0;
    uint8_t      *raw = read_layer(asset_id, PV_LAYER_MAIN, &len);
    if (raw == NULL) {
        snprintf(s_asset, sizeof(s_asset), "%s", asset_id);
        s_ok = false;
        return APP_ERR_NOT_CACHED;
    }

    /* 写另一块：当前正在显示的那块可能被渲染任务读着（本函数在锁外调用） */
    const int slot = (s_active == 0) ? 1 : 0;
    uint16_t  w    = 0;
    uint16_t  h    = 0;
    const app_err_t err = decode_to(raw, len, &s_px[slot], &s_cap[slot], 0, 0, &w, &h);
    heap_caps_free(raw);

    snprintf(s_asset, sizeof(s_asset), "%s", asset_id);
    s_ok = (err == APP_OK);
    if (err != APP_OK) {
        return err;
    }

    s_active = slot;
    s_w      = w;
    s_h      = h;

    APP_LOGI(TAG, "photo_decoded", "asset=%.8s w=%u h=%u jpeg=%uKB ms=%d",
             asset_id, (unsigned)s_w, (unsigned)s_h, (unsigned)(len / 1024),
             (int)((esp_timer_get_time() - t0) / 1000));

    out->pixels = s_px[s_active];
    out->w      = s_w;
    out->h      = s_h;
    return APP_OK;
}

/** 取（必要时认领）asset 的槽：命中 → 它自己；空槽 → 它；都满 → 最久未用 */
static pv_thumb_t *thumb_slot_for(const char *asset_id)
{
    for (int i = 0; i < PV_STRIP_MAX; i++) {
        if (strcmp(s_thumbs[i].asset, asset_id) == 0) {
            return &s_thumbs[i];
        }
    }
    for (int i = 0; i < PV_STRIP_MAX; i++) {
        if (s_thumbs[i].asset[0] == '\0') {
            return &s_thumbs[i];
        }
    }
    pv_thumb_t *victim = &s_thumbs[0];
    for (int i = 1; i < PV_STRIP_MAX; i++) {
        if (s_thumbs[i].used < victim->used) {
            victim = &s_thumbs[i];
        }
    }
    return victim;
}

app_err_t photo_view_thumb(const char *asset_id, photo_view_t *out)
{
    if (asset_id == NULL || out == NULL || asset_id[0] == '\0') {
        return APP_ERR_INVALID_ARG;
    }

    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

    pv_thumb_t *t = thumb_slot_for(asset_id);
    if (strcmp(t->asset, asset_id) != 0) {
        /* 换了主人：缓冲留着复用，但「试过没有」必须清零 ——
         * 否则上一张的失败结论会被当成这一张的，那一格永远是空卡片 */
        snprintf(t->asset, sizeof(t->asset), "%s", asset_id);
        t->tried       = false;
        t->ok          = false;
        t->tries       = 0;
        t->next_try_ms = 0;
    }
    t->used = ++s_thumb_seq;

    if (t->tried) {
        if (!t->ok || t->px == NULL) {
            return APP_ERR_DECODE; /* 真解不出来：同一 asset 不反复尝试 */
        }
        out->pixels = t->px;
        out->w      = t->w;
        out->h      = t->h;
        return APP_OK;
    }

    if ((int32_t)(t->next_try_ms - now) > 0) {
        return APP_ERR_NOT_CACHED; /* 还没到重试时刻：别每帧 fopen 一次 */
    }

    size_t   len = 0;
    uint8_t *raw = read_layer(asset_id, PV_LAYER_THUMB, &len);
    if (raw == NULL) {
        /* 「还没下下来」≠「解不出来」：L2 由 photo 域预取，晚到几百毫秒是常态。
         * 只推迟下一次尝试，不落 tried —— 否则图到了也不会再画。
         * 退避是指数的：前几次 400ms，之后逐步放宽到 5s。不这么做的话，
         * 「这张的 L2 永远取不到」会让 tick 每 400ms 重绘一次，永远不结束。 */
        t->tries = (uint8_t)((t->tries < 0xFFU) ? (t->tries + 1U) : 0xFFU);
        uint32_t wait = PV_THUMB_RETRY_MS;
        for (uint8_t i = 1; i < t->tries && wait < 5000U; i++) {
            wait *= 2U;
        }
        t->next_try_ms = now + ((wait > 5000U) ? 5000U : wait);
        return APP_ERR_NOT_CACHED;
    }

    uint16_t        w   = 0;
    uint16_t        h   = 0;
    const int64_t   t0  = esp_timer_get_time();
    const app_err_t err = decode_to(raw, len, &t->px, &t->cap, PV_THUMB_W, PV_THUMB_H, &w, &h);
    const int       ms  = (int)((esp_timer_get_time() - t0) / 1000);
    heap_caps_free(raw);
    t->tried = true;
    t->ok    = (err == APP_OK);
    if (err != APP_OK) {
        APP_LOGW(TAG, "thumb_decode_fail", "asset=%.8s jpeg=%uKB err=%d",
                 asset_id, (unsigned)(len / 1024), (int)err);
        return err;
    }
    t->w = w;
    t->h = h;

    /* 一行 INFO 是「候选条到底有没有缩略图」的唯一证据：串口看不见像素 */
    APP_LOGI(TAG, "thumb_decoded", "asset=%.8s w=%u h=%u jpeg=%uB ms=%d",
             asset_id, (unsigned)w, (unsigned)h, (unsigned)len, ms);

    out->pixels = t->px;
    out->w      = t->w;
    out->h      = t->h;
    return APP_OK;
}

/**
 * 有没有「值得再试一次」的缩略图。
 *
 * display_tick 靠它决定「同一帧要不要重画」：候选条上还缺图时，帧内容
 * 一个字都没变，但那一格会从空卡片变成真图 —— 只按 frame_equal 做差异，
 * 晚到的 L2 就永远画不出来。
 */
bool photo_view_thumb_due(void)
{
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    for (int i = 0; i < PV_STRIP_MAX; i++) {
        const pv_thumb_t *t = &s_thumbs[i];
        if (t->asset[0] == '\0' || t->ok || t->tried) {
            continue; /* 空槽 / 已有图 / 解码失败（重试也没用） */
        }
        if ((int32_t)(now - t->next_try_ms) >= 0) {
            return true;
        }
    }
    return false;
}

app_err_t photo_view_load_pair(const char *a, const char *b, photo_view_t out[2])
{
    if (a == NULL || b == NULL || out == NULL || a[0] == '\0' || b[0] == '\0') {
        return APP_ERR_INVALID_ARG;
    }
    char key[PV_ASSET_MAX * 2U + 2U];
    snprintf(key, sizeof(key), "%s|%s", a, b);

    if (strcmp(key, s_pair_key) != 0) {
        /* 换对：只解码一次，之后每帧复用；失败同样不重试成忙循环 */
        for (uint8_t i = 0; i < 2U; i++) {
            out[i].pixels = NULL;
            out[i].w = 0U;
            out[i].h = 0U;
        }
        const char *ids[2] = { a, b };
        for (uint8_t i = 0; i < 2U; i++) {
            size_t len = 0;
            uint8_t *raw = read_layer(ids[i], PV_LAYER_MAIN, &len);
            if (raw == NULL) {
                snprintf(s_pair_key, sizeof(s_pair_key), "%s", key);
                return APP_ERR_NOT_CACHED;
            }
            /* scale=0：原生 L1 尺寸，零二次缩放、不改 L1 尺寸（拍板 20） */
            const app_err_t err = decode_to(raw, len, &s_pair_px[i], &s_pair_cap[i],
                                            0U, 0U, &s_pair_w[i], &s_pair_h[i]);
            heap_caps_free(raw);
            if (err != APP_OK) {
                snprintf(s_pair_key, sizeof(s_pair_key), "%s", key);
                return err;
            }
        }
        snprintf(s_pair_key, sizeof(s_pair_key), "%s", key);
    }

    for (uint8_t i = 0; i < 2U; i++) {
        out[i].pixels = s_pair_px[i];
        out[i].w = s_pair_w[i];
        out[i].h = s_pair_h[i];
    }
    return APP_OK;
}

void photo_view_reset(void)
{
    s_asset[0] = '\0';
    s_ok       = false;
    /* 像素缓冲刻意不释放：切场景来回（照片↔提示）时反复 malloc 768KB
     * 会在 PSRAM 里留下碎片，而这两块本来就是常驻预算的一部分。
     * 缩略图缓存也不清：候选条翻页回来时它们还在。 */
}

const char *photo_view_current(void)
{
    return s_asset;
}
