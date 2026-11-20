/**
 * app_pair_text.h — 配对界面文案（唯一出处）
 *
 * 为什么放在 app_core：这些字符串有**两个**使用方 ——
 *   生产者 `app_net/pair_flow`（状态机决定说什么）与消费者 `app_ui_model`（画到屏幕上）。
 * 而渲染层禁止依赖 app_net（分层门禁会拦）。若各写一份，早晚会出现
 * "状态机认为在等网络重试，屏幕却显示配对码不对"这种自相矛盾的界面。
 * 与配对状态机（pair_flow.h）同理：跨域共享的契约只能由共同依赖定义。
 *
 * 屏幕是唯一强制载体：这里的每一句都会直接显示给用户，措辞按"长辈能读懂、
 * 且知道下一步做什么"来定，不用技术词（不写 409 / 超时 / 令牌）。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 与 pair_flow.h 的 pair_state_t 一一对应（数值由 pair_flow.c 静态断言绑定） */
typedef enum {
    APP_PAIR_ST_IDLE = 0,
    APP_PAIR_ST_TYPING,
    APP_PAIR_ST_READY,
    APP_PAIR_ST_CLAIMING,
    APP_PAIR_ST_BOUND,
    APP_PAIR_ST_LOCKED
} app_pair_view_state_t;

/* 与 pair_flow.h 的 pair_result_t 一一对应；0 表示"无错误" */
typedef enum {
    APP_PAIR_RS_OK = 0,
    APP_PAIR_RS_CODE_NOT_FOUND,
    APP_PAIR_RS_CODE_USED,
    APP_PAIR_RS_CODE_EXPIRED,
    APP_PAIR_RS_RATE_LIMITED,
    APP_PAIR_RS_NET,
    APP_PAIR_RS_MALFORMED
} app_pair_view_result_t;

/** 取一行提示；任何组合都必须返回非 NULL（屏幕上留白等于什么都不说） */
const char *app_pair_text(app_pair_view_state_t st, app_pair_view_result_t rs);

#ifdef __cplusplus
}
#endif
