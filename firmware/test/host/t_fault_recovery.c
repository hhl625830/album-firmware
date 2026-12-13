/**
 * t_fault_recovery.c — SCENE_FAULT「进去容易、出来难」的纯逻辑回归
 *
 * 真机现象：EV_OTA_FAILED（动过 flash 的真失败）把屏推进故障页后，
 * 没有任何事件能把它拉回照片页。这里用假时间戳穷举两条恢复路径：
 *   ① 到期自动回照片；② 中途照片/触摸/新命令立即回照片。
 * 同时钉死 stale 定时器代际与最短可见时长边界，防止「一次新失败被旧定时器秒清」。
 */
#include "t.h"
#include "app_state.h"
#include "fault_recovery.h"

/** 用 SCENE_IDLE 表示「不产生场景决策」（测试内的哨兵，不是设备真实行为）。 */
static app_scene_id_t decide(fault_recovery_t *r, app_event_id_t id,
                             uint32_t now_ms, uint32_t token)
{
    if (fault_recovery_event_enters(id)) {
        fault_recovery_enter(r, now_ms);
        return SCENE_FAULT;
    }
    if (id == EV_UI_FAULT_RECOVER) {
        if (fault_recovery_matches(r, token) && fault_recovery_due(r, now_ms)) {
            fault_recovery_cancel(r);
            return SCENE_PHOTO;
        }
        return SCENE_IDLE;
    }
    if (fault_recovery_active(r) && fault_recovery_event_recovers(id)) {
        fault_recovery_cancel(r);
        return SCENE_PHOTO;
    }
    return SCENE_IDLE;
}

int main(void)
{
    fault_recovery_t r;
    uint32_t token = 0U;

    t_begin("fault_recovery");

    /* 时长取值本身也是契约：8~15s，且保留可读时间。 */
    t_true(APP_FAULT_VISIBLE_MS >= 8000U, "visible_min_8s");
    t_true(APP_FAULT_VISIBLE_MS <= 15000U, "visible_max_15s");
    t_eq_int((long)APP_FAULT_VISIBLE_MS, 12000L, "visible_12s");

    /* ① OTA 真失败 → FAULT → 超时 → PHOTO */
    fault_recovery_init(&r);
    t_true(!fault_recovery_active(&r), "init_inactive");
    t_eq_int((long)decide(&r, EV_OTA_FAILED, 1000U, 0U), (long)SCENE_FAULT,
             "ota_failed_enters_fault");
    t_true(fault_recovery_active(&r), "fault_active_after_ota_fail");
    token = fault_recovery_token(&r);
    t_true(token != 0U, "token_nonzero");

    t_true(!fault_recovery_due(&r, 1000U + APP_FAULT_VISIBLE_MS - 1U),
           "not_due_one_ms_before");
    t_eq_int((long)decide(&r, EV_UI_FAULT_RECOVER,
                          1000U + APP_FAULT_VISIBLE_MS - 1U, token),
             (long)SCENE_IDLE, "timeout_early_keeps_fault");

    t_true(fault_recovery_due(&r, 1000U + APP_FAULT_VISIBLE_MS), "due_at_boundary");
    t_eq_int((long)decide(&r, EV_UI_FAULT_RECOVER,
                          1000U + APP_FAULT_VISIBLE_MS, token),
             (long)SCENE_PHOTO, "ota_failed_timeout_back_to_photo");
    t_true(!fault_recovery_active(&r), "inactive_after_timeout");

    /* 旧代定时器事件不得清掉新一次失败。 */
    const uint32_t stale = token;
    t_eq_int((long)decide(&r, EV_SD_FAULT, 50000U, 0U), (long)SCENE_FAULT,
             "second_fault_enters");
    token = fault_recovery_token(&r);
    t_true(token != stale, "token_advanced_on_reenter");
    t_eq_int((long)decide(&r, EV_UI_FAULT_RECOVER, 50000U, stale),
             (long)SCENE_IDLE, "stale_timer_ignored");
    t_true(fault_recovery_active(&r), "second_fault_still_visible");

    /* ② 故障页中途新事件 → 立即 PHOTO，不必等 12 秒。 */
    t_eq_int((long)decide(&r, EV_PHOTO_READY, 50100U, 0U), (long)SCENE_PHOTO,
             "photo_ready_leaves_fault_immediately");
    t_true(!fault_recovery_due(&r, 50100U), "no_due_after_recovery");

    t_eq_int((long)decide(&r, EV_OTA_ROLLED_BACK, 51000U, 0U), (long)SCENE_FAULT,
             "rollback_enters_fault");
    t_eq_int((long)decide(&r, EV_UI_SELECT, 51100U, 0U), (long)SCENE_PHOTO,
             "touch_select_leaves_fault_immediately");

    t_eq_int((long)decide(&r, EV_PHOTO_FAIL, 52000U, 0U), (long)SCENE_FAULT,
             "photo_fail_enters_fault");
    t_eq_int((long)decide(&r, EV_CMD_NUDGE, 52100U, 0U), (long)SCENE_PHOTO,
             "new_command_leaves_fault_immediately");

    /* 后台网络噪声不该把刚出现的故障提示一闪而过地清掉。 */
    t_eq_int((long)decide(&r, EV_SD_FAULT, 53000U, 0U), (long)SCENE_FAULT,
             "sd_fault_enters_fault");
    t_eq_int((long)decide(&r, EV_NET_DOWN, 53100U, 0U), (long)SCENE_IDLE,
             "net_down_does_not_clear_fault");
    t_true(fault_recovery_active(&r), "fault_survives_net_noise");

    /* uint32_t 毫秒约 49 天回绕：无符号差值仍应判为到期。 */
    fault_recovery_init(&r);
    token = fault_recovery_enter(&r, 0xFFFFF000U);
    t_true(!fault_recovery_due(&r, 0x00001000U), "wrap_not_due_yet");
    t_true(fault_recovery_due(&r, 0xFFFFF000U + APP_FAULT_VISIBLE_MS),
           "wrap_due_after_12s");

    /* 显式 cancel 后即使时间到位也不再恢复（避免重复切场景）。 */
    fault_recovery_cancel(&r);
    t_true(!fault_recovery_matches(&r, token), "cancel_invalidates_token");
    t_true(!fault_recovery_due(&r, 0xFFFFFFFFU), "cancel_stops_due");

    /* 入口/出口事件集合本身也是契约：漏一条就等于真机上多一个永久卡死入口。 */
    t_true(fault_recovery_event_enters(EV_PHOTO_FAIL), "enter_photo_fail");
    t_true(fault_recovery_event_enters(EV_OTA_FAILED), "enter_ota_failed");
    t_true(fault_recovery_event_enters(EV_OTA_ROLLED_BACK), "enter_rolled_back");
    t_true(fault_recovery_event_enters(EV_SD_FAULT), "enter_sd_fault");
    t_true(!fault_recovery_event_enters(EV_NET_UP), "net_up_not_fault");

    t_true(fault_recovery_event_recovers(EV_PHOTO_READY), "recover_photo_ready");
    t_true(fault_recovery_event_recovers(EV_PHOTO_LOADING), "recover_photo_loading");
    t_true(fault_recovery_event_recovers(EV_PHOTO_BROWSE), "recover_touch_browse");
    t_true(fault_recovery_event_recovers(EV_UI_SELECT), "recover_touch_select");
    t_true(fault_recovery_event_recovers(EV_KEY_ACTION), "recover_key_action");
    t_true(fault_recovery_event_recovers(EV_CMD_NUDGE), "recover_cmd_nudge");
    t_true(!fault_recovery_event_recovers(EV_NET_DOWN), "no_recover_on_net_down");
    t_true(!fault_recovery_event_recovers(EV_OTA_PROGRESS), "no_recover_on_ota_progress");

    return t_summary();
}
