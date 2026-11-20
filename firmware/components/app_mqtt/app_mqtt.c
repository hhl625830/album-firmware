/**
 * app_mqtt.c — 命令加速器（见 app_mqtt.h）
 *
 * 全文件只有一件事：把「云端说有命令」翻译成一个 EV_CMD_NUDGE 事件。
 * 曾经这里放着完整的「拉取 → 解析 → 准入 → 分发 → ack」实现，那是执行者还不存在
 * 时的占位；现在执行者（app_photo 的 cmd_exec）已就位，两套实现必须删掉一套 ——
 * 否则同一条命令会出现两个 generation floor、两次 ack、两种失败处置。
 */
#include "app_mqtt.h"

#include "app_core.h"

static const char *TAG = "app_mqtt";

static bool s_started;

app_err_t mqtt_start(void)
{
    if (s_started) {
        return APP_OK;
    }
    s_started = true;

    /* 本期不接 broker：不建任务、不占 8KB 栈。命令主链路（轮询）与它无关，
     * 少一个常驻任务就少一份被 MQTT 重连风暴牵连的风险。 */
    APP_LOGI(TAG, "deferred", "stage=M2 reason=broker_not_wired");
    return APP_OK;
}

app_err_t mqtt_notify_pending(void)
{
    app_event_t ev = {0};
    ev.id = EV_CMD_NUDGE;

    const app_err_t err = app_event_post(&ev);
    if (err != APP_OK) {
        /* 控制面队列满会丢这一条，但命令仍在服务端排队，下一轮 poll 照样拿到。
         * 这就是「MQTT 只是加速器」的具体含义：不必重试，也不必报错。 */
        APP_LOGW(TAG, "nudge_dropped", "err=%d", (int)err);
    }
    return APP_OK;
}

app_err_t mqtt_publish_state(void)
{
    return APP_ERR_NOT_SUPPORTED;
}

bool mqtt_is_connected(void)
{
    return false;
}
