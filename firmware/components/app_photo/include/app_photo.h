/**
 * app_photo.h — 照片取用与解码（开发文档 §1.2）
 *
 * 只取 L1（800x480）；超尺寸输入必须走拒绝路径，不得 OOM（§2.4 #5）。
 * 解码缓冲一律 heap_caps_malloc(..., MALLOC_CAP_SPIRAM)，DMA 缓冲才用内部 RAM。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_PHOTO_L1_W 800
#define APP_PHOTO_L1_H 480

/* L1 解码 P95 预算（§9 待 HIL-05 回填） */
#define APP_PHOTO_DECODE_P95_MS 120U

app_err_t photo_init(void);

/* 开机恢复：把上次上屏的照片重新显示（相纸心智——像一张不会断电的相片）。
 * 只在「NVS 有合法 asset_id 且本户 L1 缓存确实命中」时才上屏，否则返回
 * APP_ERR_NOT_FOUND，由调用方决定落到待机页。成功时经 EV_PHOTO_READY 自动切 SCENE_PHOTO，
 * 调用方不要再切场景（场景唯一写者是 ui_model）。 */
app_err_t photo_restore_last(void);

/* 把 asset 的 L1 送到屏幕：**只对已缓存的照片可用**（未命中返回 APP_ERR_NOT_CACHED）。
 * 取图一律走命令执行机 —— 出现第二条「先下载再上屏」的实现，两条路径迟早在
 * 重试/淘汰/ack 上给出不同答案。 */
app_err_t photo_show(const char *asset_id);

/* 预取后续候选，失败不影响当前展示 */
app_err_t photo_prefetch(const char *const asset_ids[], size_t n);

/* 同步解码；成功时 *out_rgb565 由调用方 heap_caps_free()，尺寸固定 L1 */
app_err_t photo_decode_to_buf(const uint8_t *jpeg, size_t len,
                              uint16_t **out_rgb565, uint16_t *out_w, uint16_t *out_h);

#ifdef __cplusplus
}
#endif
