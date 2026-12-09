/**
 * display_config.h — pending 响应新增展示配置字段的纯解析（V1.3 T04 / A04+A05+A09）
 *
 * 来源：GET /v1/devices/pending 的可选字段 `display_config`（非命令、不进
 * pending_commands、不需要 ack、设备存 RAM 不落盘、断电重启下次轮询自然恢复）。
 *
 * 安全纪律（与 app_search 的「拒绝而非跳过」同范式）：
 *   - 任一字段非法 / 非法 HH:MM / playlist 超长或含非法 id / 未知 template_id /
 *     竖屏配对不是两元数组 → **整份作废**，保留上一次有效快照（或缺省值）；
 *   - 结果只在 RAM，不写 NVS、不写 SD；解析失败不产生事件；
 *   - 字段只有 asset_id 与非图片标量，不含 URL / 凭证 / 字节。
 *
 * 本文件不含 ESP-IDF 头文件，host 直接 cc 编译并单测。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DISPLAY_PLAYLIST_MAX     9U    /**< 云端契约：有序播放列表 ≤9 */
#define DISPLAY_PAIR_MAX         4U    /**< 竖屏配对上限（每对 2 个 asset_id） */
#define DISPLAY_ASSET_ID_MAX     40U   /**< uuid 36 + NUL */
#define DISPLAY_TEMPLATE_MAX     32U
#define DISPLAY_TIME_MAX         6U    /**< "HH:MM" + NUL */
#define DISPLAY_INTERVAL_MIN_MS  1000U /**< 非零下发值夹紧下限 */
#define DISPLAY_INTERVAL_MAX_MS  600000U /**< 10min 上限，防云端误填 */

/** 云端预置的 6 个规则相册模板（拍板 7）；未知值整份作废 */
extern const char *const display_config_templates[];
extern const size_t display_config_template_count;

typedef struct {
    uint8_t start_hour;
    uint8_t start_min;
    uint8_t end_hour;
    uint8_t end_min;
} display_quiet_t;

typedef struct {
    /** 0 = 云端尚未标定（当前线上值），设备用 app_photo/slideshow.h 的骨架常量；
     *  非零值夹紧到 [DISPLAY_INTERVAL_MIN_MS, DISPLAY_INTERVAL_MAX_MS]。 */
    uint32_t interval_ms;
} display_slideshow_t;

typedef struct {
    char    template_id[DISPLAY_TEMPLATE_MAX];
    char    playlist[DISPLAY_PLAYLIST_MAX][DISPLAY_ASSET_ID_MAX];
    uint8_t count;
} display_album_t;

typedef struct {
    char pairs[DISPLAY_PAIR_MAX][2][DISPLAY_ASSET_ID_MAX];
    uint8_t count;
} display_pairs_t;

typedef struct {
    bool               valid;     /**< 是否曾成功解析过（缺省快照为 false） */
    display_quiet_t    quiet;     /**< 缺省 22:00-07:00 */
    display_slideshow_t slideshow;/**< 缺省 interval_ms=0 */
    display_album_t    album;
    display_pairs_t    pairs;
} display_config_t;

/**
 * 解析 pending 的 display_config 片段。
 *
 * @param json    完整 pending 响应体
 * @param len     响应体长度（不可信字节，按 len 界内读）
 * @param out     成功时写入的本地临时快照；NULL 表示直接更新模块内 RAM 快照
 * @return APP_OK 成功；APP_ERR_NOT_FOUND 没有该字段；其它 = 非法，**快照不变**。
 */
app_err_t display_config_parse(const char *json, size_t len, display_config_t *out);

/** 取当前 RAM 快照（只读，调用方不得改）。始终返回非空指针。 */
const display_config_t *display_config_snapshot(void);

/**
 * 两份快照**语义**是否不同（逐字段比较，padding/未使用字节不参与）。
 *
 * 为什么需要：pending 每 3s 回一次，`display_config` 几乎每次都原样重发。
 * 若每次解析成功都当「配置变了」，消费方（轮播 / UI / 竖屏配对）就被反复
 * 重新初始化 —— 轮播尤其致命：每 3s 重置一次节拍，间隔永远攒不够，
 * 「到点换图」永远不会发生。只有真变化才通知。
 *
 * @param a,b 任一为 NULL 按「与空配置不同」处理（首次解析即视为变化）。
 */
bool display_config_changed(const display_config_t *a, const display_config_t *b);

/** 仅供 host 单测复位：把模块内快照清回缺省值。 */
void display_config_reset_for_test(void);

/** 缺省快照：22:00-07:00、interval=0、空列表、空配对。 */
void display_config_default(display_config_t *out);

/** 时刻是否落在免打扰窗内（支持跨午夜；start==end 视为全天免打扰）。 */
bool display_config_in_quiet(const display_config_t *cfg, uint8_t hour, uint8_t minute);

/** 某 asset 是否属于某个竖屏对；命中把搭档写进 other（可传 NULL 只查询）。 */
bool display_config_pair_for(const display_config_t *cfg, const char *asset_id,
                             char *other, size_t other_cap);

#ifdef __cplusplus
}
#endif
