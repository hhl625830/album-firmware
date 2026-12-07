/**
 * mqtt.config.ts — MQTT nudge 配置的唯一出处
 *
 * 纪律（架构 §7.4）：业务代码禁止散落 process.env.MQTT_*，一律从这里取。
 * 本模块是纯函数集合，无副作用、不加载 mqtt.js，便于单测切换开关态。
 *
 * 默认值刻意保守：MQTT_ENABLED=false、300ms 连接预算、固定 topic 前缀。
 * 任何环境变量非法都收敛到默认值，绝不因为配置写错拖垮 display 主链路。
 */

/** 契约前缀；改动必须同步 EMQX ACL 与固件常量（架构 §5.1） */
export const DEFAULT_MQTT_TOPIC_PREFIX = 'album/v1/devices'

/** 连接 + publish 的统一兜底预算，硬上限 300ms（架构 §5.1 / §7.2） */
export const DEFAULT_MQTT_CONNECT_TIMEOUT_MS = 300
export const MAX_MQTT_CONNECT_TIMEOUT_MS = 300

function envOf(name: string): string {
  return (process.env[name] || '').trim()
}

/** 只有 1/true/yes/on 视为开启；空值或拼错一律关闭，避免误连 broker */
export function mqttEnabled(): boolean {
  const raw = envOf('MQTT_ENABLED').toLowerCase()
  return raw === '1' || raw === 'true' || raw === 'yes' || raw === 'on'
}

/** broker 地址；本期只走 mqtt://，不支持 mqtts://（P1 已拍板 A：不上 TLS） */
export function mqttBrokerUrl(): string {
  return envOf('MQTT_BROKER_URL') || 'mqtt://127.0.0.1:1883'
}

/** CONNECT username，须与 Service JWT 的 did claim 一致 */
export function mqttUsername(): string {
  return envOf('MQTT_USERNAME') || 'album-backend'
}

/** 统一超时预算：非法值、0、负数、超过 300ms 都收敛到 300ms */
export function mqttConnectTimeoutMs(): number {
  const raw = envOf('MQTT_CONNECT_TIMEOUT_MS')
  if (!raw) return DEFAULT_MQTT_CONNECT_TIMEOUT_MS
  const parsed = Number(raw)
  if (!Number.isFinite(parsed) || parsed <= 0) return DEFAULT_MQTT_CONNECT_TIMEOUT_MS
  return Math.min(Math.floor(parsed), MAX_MQTT_CONNECT_TIMEOUT_MS)
}

/** 去掉尾部斜杠，避免拼出 `album/v1/devices//dev-x/cmd-nudge` */
export function mqttTopicPrefix(): string {
  const prefix = envOf('MQTT_TOPIC_PREFIX') || DEFAULT_MQTT_TOPIC_PREFIX
  return prefix.replace(/\/+$/, '')
}

/** nudge topic 的唯一构造函数：末段只有 device_id，绝不带户号/资产/代次 */
export function nudgeTopic(deviceId: string): string {
  return `${mqttTopicPrefix()}/${deviceId}/cmd-nudge`
}
