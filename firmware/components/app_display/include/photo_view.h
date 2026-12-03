/**
 * photo_view.h — 照片像素：缓存文件 → RGB565 帧缓冲（app_display 内部头，不对外）
 *
 * 为什么解码放在 app_display 而不是 app_photo：
 *   app_photo 管「把字节搬到本地」，它不该知道屏幕多大、像素什么格式；
 *   解码的产物是「一块能直接给 LVGL 的像素」，它的生命周期与控件绑定，
 *   唯一能判断「这块还能不能扔」的是渲染侧。放 app_photo 就得把这层判断
 *   通过事件/引用槽传过来，而 768KB 的图过不了 8KB 的数据面槽位。
 *
 * 只读依赖 app_storage（cache_load），不碰 net/mqtt —— 分层红线不变。
 *
 * 主图两块缓冲轮换（A/B）：解码在 LVGL 锁外进行，而锁外可能有正在进行的渲染
 * 在读当前那块；原地覆盖会让人看到半张旧图半张新图。多占 768KB 换掉整类竞态，
 * 在 15MB 空闲 PSRAM 上是划算的。缩略图同理，但一格只有 160×96（30KB）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"
#include "cand_layout.h" /* 候选条每页格数：缩略图缓存必须按同一个数分槽 */

#ifdef __cplusplus
extern "C" {
#endif

/** 缩略图槽数 = 候选条一页的格数（多留没有意义：一页之外看不见） */
#define PV_STRIP_MAX CAND_PER_PAGE

/** 解码结果。pixels 归本模块所有，**调用方不得释放**，下一次 load 会整体作废 */
typedef struct {
    const void *pixels; /* RGB565，行优先，stride = w*2 */
    uint16_t    w;
    uint16_t    h;
} photo_view_t;

/**
 * 一帧要用的全部像素。
 *
 * 主图与缩略图分开传而不是合成一张结构体表：主图有「还没解好就不画」的语义，
 * 缩略图是「有几格画几格」，两者缺失时的处理不同，混在一个字段里只能靠猜。
 */
typedef struct {
    const photo_view_t *photo;  /* NULL = 这一帧没有可用像素（LOADING 或解码失败） */
    const photo_view_t *thumbs; /* 长度 PV_STRIP_MAX；pixels==NULL 表示该格暂无缩略图 */
    /** A09 竖屏配对：长度 2 的既有 L1 解码结果。任一张失败时 pair[0/1].pixels 为 NULL，
     *  渲染层按 disp_pair_layout() 回退完整适配单张。不新增解码路径、不改 L1 尺寸。 */
    const photo_view_t *pair;
} photo_set_t;

/**
 * 确保 asset 的 L1 层已解码到 PSRAM（800×480，与屏幕 1:1）。
 *
 * 同一 asset 重复调用是廉价操作（直接返回缓存），适合每帧调用。
 * **慢**（读 SD + 解码，百毫秒级），禁止在持有 LVGL 锁时调用。
 *
 * 失败语义：同一个 asset 失败后不再重试，直到 photo_view_reset() ——
 * 否则每 33ms 一次的 tick 会把解码失败变成持续占 CPU 的死循环。
 */
app_err_t photo_view_load(const char *asset_id, photo_view_t *out);

/**
 * 取某张的 L2 缩略图（320×192 源 → 直接解成 160×96，正好一格）。
 *
 * 用解码器的整数降采样（1/2）而不是先解 320×192 再让 LVGL 缩放：
 * 省一半 PSRAM、省一次全图缩放，而且 160×96 是 8 的整数倍，满足缩放约束。
 * 缓存按 asset_id 分槽（PV_STRIP_MAX 个），满了淘汰最久未用的一格 ——
 * 当页正在显示的那几格刚被 touch 过，永远不会是被淘汰的那个。
 */
app_err_t photo_view_thumb(const char *asset_id, photo_view_t *out);

/**
 * A09：把一对 asset 的 L1 解到两块独立缓冲（原生尺寸、零二次缩放）。
 * 成功写入 out[0]/out[1]；任一张缺缓存或解码失败返回 APP_ERR_NOT_CACHED / APP_ERR_DECODE，
 * 调用方**整对回退**到完整适配单张（不画半对）。
 */
app_err_t photo_view_load_pair(const char *a, const char *b, photo_view_t out[2]);

/**
 * 是否有「L2 还没落盘、但过一会儿可能就有了」的缩略图槽。
 *
 * 渲染层用它突破「帧内容没变就不重画」的差异判断：候选条上还缺某一格时，
 * 帧的字段一个字都没变，但那一格会从空卡片变成真图 —— 只看 frame_equal 的话，
 * 晚到几百毫秒的缩略图就永远画不出来。
 *
 * 返回 true 的频率由内部退避控制（每槽 400ms），不会把 tick 变成忙循环。
 */
bool photo_view_thumb_due(void);

/** 忘掉当前主图 asset（切场景/无照片时调用）。像素缓冲保留，避免来回 malloc。 */
void photo_view_reset(void);

/** 已解码的 asset_id；空串表示当前无图。仅用于日志与自检。 */
const char *photo_view_current(void);

#ifdef __cplusplus
}
#endif
