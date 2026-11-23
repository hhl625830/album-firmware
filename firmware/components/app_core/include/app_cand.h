/**
 * app_cand.h — 本轮检索候选的会话态（技术方案 §4.2.4 / §5.3）
 *
 * 为什么这张表在 app_core 而不在 app_photo / app_display：
 *
 *   - `app_photo` 需要它（点选后取 asset_id 上屏）；
 *   - `app_display` 需要它（画条、算命中、知道翻到第几页）；
 *   - `app_touch` 需要它（手指点到第几张）；
 *
 * 而分层表里 `app_touch` 只能依赖 `app_core`，`app_display` 不能依赖 `app_photo`
 * （会把网络栈拖进渲染层）。三者唯一的公共祖先就是 app_core，所以候选表放在这里，
 * 和 `app_state` 一样是跨域只读运行态：**写者唯一（本模块订阅事件后写），读者随便读**。
 *
 * 为什么不放 ui_model：它只是渲染决策的输入，不是数据主人。放进去就会出现
 * 「ui_model 里有 5 张、photo 里是旧一轮的 3 张」这种两份真相。
 *
 * 页码也在这里：翻页是 display 与 touch 必须一致的东西，分开存就会出现
 * 「按第 2 页画的条、按第 1 页判的命中」。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_err.h"
#include "app_search.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 每页格数。这个数字是**契约**不只是布局参数：它同时决定页码语义与命中下标，
 * 所以放 app_core；具体像素几何在 `cand_layout.h`。
 * 5 而不是 3 或 9：5×160 = 800 整除，无间隙无缩放（见 cand_layout.h）。
 */
#define APP_CAND_PER_PAGE 5

/** count → 总页数；count<=1 时为 0（不画条，也就没有"页"这回事） */
static inline uint8_t app_cand_pages_of(uint8_t count)
{
    if (count <= 1U) {
        return 0U;
    }
    return (uint8_t)((count + APP_CAND_PER_PAGE - 1U) / APP_CAND_PER_PAGE);
}

/** 总下标 → 所在页（0 基），纯算术，不做范围校验 */
static inline uint8_t app_cand_page_of_index(uint8_t index)
{
    return (uint8_t)(index / APP_CAND_PER_PAGE);
}

/**
 * 订阅检索事件（EV_SEARCH_RESULT / START / NOT_FOUND / DEGRADED）并复位。
 * 只由 app_core_init() 调用一次。
 */
app_err_t app_cand_init(void);

/** 本轮候选张数（0 = 没有候选） */
uint8_t app_cand_count(void);

/** 整块拷贝候选列表；无候选时返回 count=0 的空结构，不返回错误 */
app_err_t app_cand_get(app_search_result_t *out);

/** 取第 index 张的 asset_id 到 buf（NUL 结尾）。越界返回 APP_ERR_INVALID_ARG */
app_err_t app_cand_at(uint8_t index, char *buf, size_t cap);

/** 清空候选并把页码复位（新一轮检索 / 未找到 / 降级回答时由事件驱动） */
void app_cand_clear(void);

/* --------------------------------------------------------------- 翻页 */

uint8_t app_cand_page(void);

/** 总页数（= app_cand_pages_of(count)）；无候选时为 0 */
uint8_t app_cand_page_count(void);

/** 设页码，越界自动 clamp 到 [0, pages-1]；无候选时恒为 0 */
app_err_t app_cand_set_page(uint8_t page);

void app_cand_page_next(void);
void app_cand_page_prev(void);

/* ------------------------------------------------- 选择态（观看 / 选择 两态） */

/**
 * 选择态闲置多久自动退出，单位 ms。
 *
 * 20s 的取法：老人从看懂三张缩略图到伸手去点，实测要 5~10s（还得先找眼镜）；
 * 20s 留一倍余量，又不至于用户走开一趟回来发现条子还挂着遮住照片。
 */
#define APP_CAND_SELECT_IDLE_MS 20000U

/**
 * 此刻屏幕上该不该出现候选条。
 *
 * 与 `app_cand_count() > 1` 不是一回事：那条判据的后果是「搜过一次之后
 * 这台相框就再也不是相框」—— 点选不退、无人再搜就永远遮着底部 1/5。
 */
bool app_cand_selecting(void);

/** 进入选择态（轻触照片召回时用）。候选 ≤1 张时无效，返回 false。 */
bool app_cand_select_begin(void);

/** 退出选择态（点选之后用）。候选表保留，可再次召回。 */
void app_cand_select_end(void);

/** 挑动刷新：翻页时调用，延长超时 */
void app_cand_select_touch(void);

/**
 * 超时检查，需要被周期性调用（display_tick 是唯一的节拍）。
 * 返回 true 表示这一次刚刚因超时退出，调用方可据此打一行日志。
 */
bool app_cand_select_poll(void);

#ifdef __cplusplus
}
#endif
