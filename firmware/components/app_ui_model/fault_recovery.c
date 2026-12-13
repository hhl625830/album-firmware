/**
 * fault_recovery.c — SCENE_FAULT 的退出判据（纯逻辑）
 *
 * 本文件不碰 app_state / app_event 总线 / LVGL，只回答三个问题：
 *   ① 这条事件是不是故障入口；② 现在是否过了最短可见时长；
 *   ③ 这条事件是否允许提前退出。
 * 真正的「回照片」由 app_ui_model 通过 set_scene()/app_state_set_scene() 完成，
 * 恢复动作绝不在这里直接调渲染层。
 */
#include "fault_recovery.h"

void fault_recovery_init(fault_recovery_t *r)
{
    if (r == NULL) {
        return;
    }
    r->entered_ms = 0U;
    r->token = 0U;
    r->active = false;
}

uint32_t fault_recovery_enter(fault_recovery_t *r, uint32_t now_ms)
{
    if (r == NULL) {
        return 0U;
    }
    r->entered_ms = now_ms;
    r->active = true;
    /* token 跳过 0：0 保留给「未初始化 / 无效代」，便于日志与测试区分。 */
    r->token++;
    if (r->token == 0U) {
        r->token = 1U;
    }
    return r->token;
}

void fault_recovery_cancel(fault_recovery_t *r)
{
    if (r == NULL) {
        return;
    }
    r->active = false;
    /* 代际也前进：即使旧定时器的事件已在队列里，到达时也会被 matches 拒绝。 */
    r->token++;
    if (r->token == 0U) {
        r->token = 1U;
    }
}

bool fault_recovery_active(const fault_recovery_t *r)
{
    return (r != NULL) && r->active;
}

uint32_t fault_recovery_token(const fault_recovery_t *r)
{
    return (r != NULL) ? r->token : 0U;
}

bool fault_recovery_due(const fault_recovery_t *r, uint32_t now_ms)
{
    if (!fault_recovery_active(r)) {
        return false;
    }
    /* 无符号差值：uint32_t 毫秒约 49 天回绕一次，跨回绕仍然正确。 */
    return (uint32_t)(now_ms - r->entered_ms) >= (uint32_t)APP_FAULT_VISIBLE_MS;
}

bool fault_recovery_matches(const fault_recovery_t *r, uint32_t token)
{
    return fault_recovery_active(r) && (r->token == token) && (token != 0U);
}

bool fault_recovery_event_enters(app_event_id_t id)
{
    switch (id) {
    case EV_PHOTO_FAIL:
    case EV_OTA_FAILED:
    case EV_OTA_ROLLED_BACK:
    case EV_SD_FAULT:
        return true;
    default:
        return false;
    }
}

bool fault_recovery_event_recovers(app_event_id_t id)
{
    switch (id) {
    /* 新照片/正在换图：用户要的图已经在路上，故障页必须让位。 */
    case EV_PHOTO_READY:
    case EV_PHOTO_LOADING:
    case EV_PHOTO_BROWSE:
    case EV_UI_SELECT:
    /* 触摸与 4 键手势：任何主动操作都说明用户在场，不该被故障页拦住。 */
    case EV_KEY_ACTION:
    case EV_UI_UNBIND_HOLD:
    case EV_UI_UNBIND_ASK:
    case EV_UI_UNBIND_CHOICE:
    case EV_PAIR_KEY:
    /* 新命令：MQTT 加速提示与语音命令入口。 */
    case EV_CMD_NUDGE:
    case EV_VOICE_WAKE:
    case EV_SEARCH_START:
        return true;
    default:
        /* 网络抖动等后台事件不该清掉刚出现、还没读到的故障提示。 */
        return false;
    }
}
