/**
 * fault_recovery.h — SCENE_FAULT 的可见时长与退出判据（纯逻辑，host 可测）
 *
 * 背景：EV_OTA_FAILED 等事件把屏幕推进 SCENE_FAULT 后，此前没有任何事件能把它拉回来，
 * 真机上一次「动过 flash 的升级失败」就永久停在故障页。这里把「该显示多久、
 * 哪些事件能提前退出、超时到期没有」抽成不依赖 LVGL / FreeRTOS / esp_timer 的判定，
 * 设备侧由 app_ui_model 用它驱动一次性定时器，host 侧用假时间戳穷举边界。
 *
 * 时间统一用 uint32_t 毫秒，且只用差值比较（now - entered），因此 49 天回绕安全。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_event.h"

/**
 * 故障提示最短可见时长：12 秒。
 *
 * 取值理由：
 *   - 屏上是标题 + 副行两句话（如「升级失败 / 已保留当前版本」），正常阅读 2~3 秒，
 *     12 秒可供读两遍，避免「一闪而过、用户以为没提示」；
 *   - 仍在建议区间 8~15 秒内，且短于 ota_sm.h 的 30 秒开机确认窗口
 *     （OTA_BOOT_GRACE_MS），用户看到提示后不会在回滚完成前一直卡在故障页；
 *   - 比「等下一次照片/命令才恢复」确定性强：不依赖用户是否操作。
 */
#define APP_FAULT_VISIBLE_MS 12000U

typedef struct {
    uint32_t entered_ms; /* 最近一次进入 FAULT 的时间戳 */
    uint32_t token;      /* 代际号：丢弃上一代故障的迟到定时器事件 */
    bool     active;     /* 是否正处于「故障提示需可见」窗口 */
} fault_recovery_t;

/** 清零状态。token 归零，此后第一次 enter 得到 1。 */
void fault_recovery_init(fault_recovery_t *r);

/** 进入故障提示窗口，返回本代 token（非 0）；重复进入会重新计时并作废旧代。 */
uint32_t fault_recovery_enter(fault_recovery_t *r, uint32_t now_ms);

/** 退出/取消故障窗口；旧代 token 立即失效。 */
void fault_recovery_cancel(fault_recovery_t *r);

bool fault_recovery_active(const fault_recovery_t *r);
uint32_t fault_recovery_token(const fault_recovery_t *r);

/** 到期判定：已进入且 (now - entered) >= APP_FAULT_VISIBLE_MS。 */
bool fault_recovery_due(const fault_recovery_t *r, uint32_t now_ms);

/** 定时器事件代际核对：只认最近一次 enter 发出的 token。 */
bool fault_recovery_matches(const fault_recovery_t *r, uint32_t token);

/** 这些事件会进入 SCENE_FAULT（与 app_ui_model 的 switch 一一对应）。 */
bool fault_recovery_event_enters(app_event_id_t id);

/**
 * 这些事件在故障窗口内表示「用户已经在操作 / 新内容已到」，
 * 可以立即离开故障页回照片；其后事件自身的语义照常执行。
 */
bool fault_recovery_event_recovers(app_event_id_t id);
