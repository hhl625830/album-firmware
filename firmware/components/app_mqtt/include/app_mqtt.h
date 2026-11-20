/**
 * app_mqtt.h — 命令通道的加速器（开发文档 §4.4 / 技术方案 §4.8）
 *
 * 命令主链路是**设备主动轮询** `GET /v1/devices/pending`（在 `app_photo` 域内闭环，
 * 见 cmd_exec.h），MQTT 只做一件事：收到「有命令」的通知后喊一声「立刻拉一次」。
 *
 * 为什么这样切：家用网络里长连接断掉是常态，把正确性建在 MQTT 上等于建在运气上。
 * 于是 MQTT 丢失、乱序、重复投递都不影响任何结果 —— 最坏情况是晚一个心跳周期
 * 才去拉，而心跳周期由轮询自己保证。也正因为如此，本模块**不做准入、不解析命令、
 * 不 ack**：那些事只能有一个执行者（app_photo），两处实现迟早判出不同结论。
 *
 * 本期（M1）不接 broker：`mqtt_start()` 只登记状态，不建任务、不占栈。
 * M2 接入时在 `mqtt_start()` 里按任务表创建 `APP_TASK_MQTT`，消息回调只调
 * `mqtt_notify_pending()`，其余什么都不用改。
 */
#pragma once

#include <stdbool.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动加速器。broker 未接入前是幂等空操作（不建任务） */
app_err_t mqtt_start(void);

/**
 * 「云端说有命令」——投一个 EV_CMD_NUDGE，由命令执行机立刻拉一次。
 * 这个调用**不可能失败到影响正确性**：最坏情况是这一声没喊到，下一个心跳周期照常拉。
 */
app_err_t mqtt_notify_pending(void);

/**
 * retained 状态摘要（online / fw / cache / rssi，不含 household_id）。
 * 本期未接 broker：在线状态由 pending 轮询刷新 last_seen_at 体现，
 * 单独上报只会多一个可能说谎的数据源。
 */
app_err_t mqtt_publish_state(void);

/** MQTT 通道是否就绪。未接 broker 时恒为 false（别拿它当"在线"用） */
bool mqtt_is_connected(void);

#ifdef __cplusplus
}
#endif
