/**
 * app_mqtt.h — 命令通道的加速器（开发文档 §4.4 / 技术方案 §4.8 / V1.5 §3）
 *
 * 命令主链路是**设备主动轮询** `GET /v1/devices/pending`（在 `app_photo` 域内闭环，
 * 见 cmd_exec.h），MQTT 只做一件事：收到「有命令」的通知后喊一声「立刻拉一次」。
 *
 * 为什么这样切：家用网络里长连接断掉是常态，把正确性建在 MQTT 上等于建在运气上。
 * 于是 MQTT 丢失、乱序、重复投递都不影响任何结果 —— 最坏情况是晚一个心跳周期
 * 才去拉，而心跳周期由轮询自己保证。也正因为如此，本模块**不做准入、不解析命令、
 * 不 ack**：那些事只能有一个执行者（app_photo），两处实现迟早判出不同结论。
 *
 * 本期（M2）接 broker：`mqtt_start()` **只在已配对态**创建 `APP_TASK_MQTT`；
 * 未配对时只打日志、不建任务、不占 8KB 栈（配网阶段 BLE 还开着，内存最紧）。
 * 消息回调只调 `mqtt_notify_pending()`，其余什么都不用改。
 *
 * 令牌是 24h JWT（`net_ensure_token()` 换取），过期后 EMQX 会断连；
 * 任务按 1/2/4/8/30s 退避重连并换票，**token 过期断连属正常路径**，不是故障。
 * broker 连不上时轮询主链路照常工作。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "app_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动加速器。幂等：已配对则创建 APP_TASK_MQTT；未配对只打日志不建任务 */
app_err_t mqtt_start(void);

/**
 * 从服务基址派生 MQTT broker URL（纯函数，不依赖任何 ESP API，host 单测覆盖）。
 *
 * 只做 scheme + host 提取，端口固定 1883（本期明文，不上 TLS）；丢弃原 URL 的
 * 端口与 path。无 scheme / 非 http(s) / 空 host / IPv6 / 缓冲不足都返回错误，
 * **绝不臆造地址** —— 派生失败时调用方放弃连接，轮询主链路照常工作。
 *
 * @param base 服务基址（如 `http://192.168.1.10:8000`）
 * @param out  输出缓冲，成功时写入 `mqtt://<host>:1883`
 * @param cap  out 容量（字节）
 * @return APP_OK / APP_ERR_INVALID_ARG（输入不可派生）/ APP_ERR_NO_MEM（缓冲不足）
 */
app_err_t mqtt_broker_url_from_base(const char *base, char *out, size_t cap);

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

/**
 * MQTT 通道连接状态，**仅作诊断**：断线/未配对/未建任务时为 false。
 * 禁止拿它当「设备在线」——在线的唯一事实仍是 pending 轮询刷新 last_seen_at。
 */
bool mqtt_is_connected(void);

#ifdef __cplusplus
}
#endif
