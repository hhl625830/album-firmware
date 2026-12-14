/**
 * app_ui_model.h — 事件到视图模型的唯一映射层（开发文档 §1.2）
 *
 * 只消费事件、只产出快照；不碰 LVGL、不发请求。app_display 每帧读快照渲染。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_err.h"
#include "app_event.h"
#include "app_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_MODEL_TITLE_MAX 48
#define UI_MODEL_TEXT_MAX  96
/**
 * 配对码位数。与 pair_flow.h 的 PAIR_CODE_LEN 必须相同 —— 但本层不能 include
 * app_net（分层红线），所以各自定义、由 host 断言在 t_disp_policy 里对齐。
 */
#define UI_MODEL_ENTRY_MAX 6
#define UI_MODEL_ASSET_MAX 40 /* UUID 36 + '\0' */

typedef struct {
    app_scene_id_t scene;
    bool           low_confidence;
    bool           muted;
    bool           net_up;
    /**
     * 本次检索结果是否降级（引擎降级但仍有候选）。
     *
     * 写者唯一 = 本文件（`EV_SEARCH_RESULT` 的载荷尾部 flags 字节），读者 = disp_policy
     * （据此点亮 `DISP_BADGE_DEGRADED`）。**不另开事件**：值事件与句柄事件之间没有
     * 顺序契约，拆两条会出现「角标先到、结果后到」，用户看到"结果可能不准"却看不到结果。
     */
    bool           degraded;
    uint8_t        progress;   /* 0~100，OTA / 下载进度 */
    uint8_t        entry_len;  /* 配对码已输入位数（0~6，屏幕画 6 个格子） */
    /**
     * 已输入的码字符本身（'\0' 结尾，未输入的位是 '\0'）。
     *
     * 为什么光有位数不够：屏幕上画的是「6 个格子」，只告诉渲染层「输了 3 位」，
     * 它只能把前 3 格涂实心 —— 用户看到 3 个白块，不知道自己输的是 1 还是 9，
     * 输错一位也无从核对。这是配对失败率最高的原因（输错却看不出来）。
     * 所以码字符必须随事件一起到渲染层，而不是让渲染层去反查 pair_flow。
     */
    char           entry[UI_MODEL_ENTRY_MAX + 1];
    /** 配对状态（app_pair_view_state_t）。渲染层据此决定键盘置不置灰：
     *  在途 / 冷却时按键本就会被 pair_flow 拒绝，不置灰就成了「按了没反应」 */
    uint8_t        pair_state;
    /** 本轮检索返回的候选张数（0 = 没有候选条）。1 张时不画条，直接全屏展示。
     *  由 ui_model_snapshot() 现读 app_cand，不在本结构里长期驻留 —— 候选表本体
     *  归 app_cand（唯一写者），这里留一份就是两份真相。 */
    uint8_t        cand_count;
    /** V1.9 T35：扫描列表条数（0 = 无列表；WIFI_LIST 场景下有效）。
     *  列表本体存本文件的 PSRAM 固定表，快照只带条数，避免每帧拷 480B。 */
    uint8_t        wifi_count;
    /**
     * 长按进行中（已过 1.2s，还没到 3s）。
     *
     * 为什么进快照而不是走正文：正文在独占态下会被吞掉，而这条提示必须在
     * 「用户按住手指」的那两秒里立刻出现/消失。它由 `EV_UI_UNBIND_HOLD` 写、
     * 由 disp_policy 折算成顶部横条（DISP_STRIP_UNBIND），不占标题/正文。
     */
    bool           unbind_hold;
    char           title[UI_MODEL_TITLE_MAX];
    char           text[UI_MODEL_TEXT_MAX];
    char           asset_id[UI_MODEL_ASSET_MAX];
} ui_model_snapshot_t;

app_err_t ui_model_init(void);

/**
 * 请求切场景。**场景的唯一入口**：它同时更新快照与运行态。
 *
 * 未绑定期间 PAIR 独占屏幕，此调用会被忽略（配对输入不能被后台事件顶掉）。
 * 返回 APP_OK 只代表「请求已受理」，不代表真的切了 —— 需要确认就再读快照。
 */
app_err_t ui_model_set_scene(app_scene_id_t scene);

/* 事件总线订阅回调（运行在 app_core 分发任务上下文，禁止阻塞） */
void      ui_model_on_event(const app_event_t *ev, void *ctx);

app_err_t ui_model_snapshot(ui_model_snapshot_t *out);

/**
 * V1.9 T35：读取扫描列表第 index 条（SSID + RSSI）。
 *
 * 列表是 UI 瞬态，存本文件的 PSRAM 固定表；display 依赖 ui_model，直接读这里，
 * 不把 480B 列表塞进每帧快照。index 越界返回 APP_ERR_INVALID_ARG。
 */
app_err_t ui_model_wifi_ap(uint8_t index, char ssid[33], int8_t *rssi);

#ifdef __cplusplus
}
#endif
