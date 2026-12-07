/**
 * browse.h — 主界面左右滑动浏览「已缓存照片」的下标推进（纯逻辑）
 *
 * 为什么要有这一层：这台设备的主界面此前只会显示「服务端命令推过来的那一张」，
 * 缓存里另外几百张照片没有任何入口 —— 用户在屏幕上左右滑十几次，固件都收到了手势
 * （`app_touch: event=gesture … act=0 strip=0 sel=0`），却因为「观看态一律不翻页」
 * 而不做任何事。那张照片明明就在 SD 卡里，屏幕却假装它不存在。
 *
 * 只算**下标**：第 ordinal 位是哪张照片由 cache_index 回答（cache_index_asset_at），
 * 本文件不碰缓存、不碰 SD、不碰事件总线 —— 于是 0 张 / 1 张 / 当前不在索引里 /
 * 首尾环绕这些边界可以在 host 上穷举，不必插卡上板滑屏。
 *
 * 顺序约定（与 cache_index 的浏览快照一致）：**按 used_at 倒序，最新在前**，
 * 下标 0 是最近用过的那张。于是「往右滑 = 更早的照片」符合相册心智。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* 方向常量（APP_BROWSE_DIR_*）与 EV_PHOTO_BROWSE 的载荷定义放在 app_event.h：
 * 那是契约的唯一定义处，判据（touch）与消费（photo）都从这里取，不许各写一份字面量。 */
#include "app_event.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 从 cur_index 出发走一步，返回目标下标。
 *
 * 边界都由本函数吸收，调用方（app_photo）不需要再判一次：
 *   - count <= 0：返回 -1，无照片可浏览，调用方只打日志；
 *   - count == 1：返回 0（原地）—— 而不是 -1。让调用方靠「目标 == 当前」自己跳过，
 *     是把「没有变化」这件事重复表达了两遍，两处迟早不一致；
 *   - cur_index 无效（-1 / 越界，即当前照片不在索引里：刚解绑清空、缓存刚被淘汰、
 *     或屏上还没上过图）：NEXT 给最新的 0，PREV 给最旧的 count-1。用户看不到「当前」，
 *     两个方向各给一端是唯一说得通的选择；
 *   - 其余：环形推进，最后一张 NEXT 回到 0，第一张 PREV 回到 count-1。
 *
 * dir 只认 APP_BROWSE_DIR_PREV，其它值一律当 NEXT：载荷是 uint8_t，写坏了也不该
 * 变成「滑了没反应」—— 那正是本次要修的症状。
 */
static inline int browse_step(int count, int cur_index, uint8_t dir)
{
    if (count <= 0) {
        return -1;
    }
    if (count == 1) {
        return 0;
    }
    if (cur_index < 0 || cur_index >= count) {
        return (dir == APP_BROWSE_DIR_PREV) ? (count - 1) : 0;
    }
    const int step = (dir == APP_BROWSE_DIR_PREV) ? -1 : 1;
    /* C 的 % 对负数取整方向是实现定义的隐式约定：+n 再取模保证落回 [0, n) */
    return ((cur_index + step) % count + count) % count;
}

#ifdef __cplusplus
}
#endif
