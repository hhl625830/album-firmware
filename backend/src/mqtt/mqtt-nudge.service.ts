/**
 * mqtt-nudge.service.ts — 命令入库后的极简 nudge（fire-and-forget）
 *
 * 这是加速链路，不是正确性链路：命令仍在 pending_commands 里，设备仍靠轮询兜底。
 * 所以这里的每一条路径都必须"宁可丢，不可拖"：
 *   1. enabled=false → 连 mqtt.js 都不加载，publish 空操作；
 *   2. 未连接才 connectAsync，整体预算 <= 300ms（架构 §5.1 的"连接 + publish 统一兜底"）；
 *   3. 整体 try/catch，失败只 logger.warn，绝不抛给 display()；
 *   4. topic 末段只有 device_id，payload 单字节 "1"，QoS0、retain=false。
 */
import { randomUUID } from 'node:crypto'
import { Injectable, Logger, OnModuleDestroy, OnModuleInit } from '@nestjs/common'
import type { MqttClient } from 'mqtt'
import {
  SERVICE_JWT_RENEW_MARGIN_S,
  SERVICE_JWT_TTL_S,
  signService
} from '../common/tokens'
import {
  mqttBrokerUrl,
  mqttConnectTimeoutMs,
  mqttEnabled,
  mqttTopicPrefix,
  mqttUsername,
  nudgeTopic
} from './mqtt.config'

/** mqtt.js 的运行时命名空间；类型从包里取，运行时按需加载 */
type MqttModule = typeof import('mqtt')

@Injectable()
export class MqttNudgeService implements OnModuleInit, OnModuleDestroy {
  private readonly logger = new Logger(MqttNudgeService.name)
  private readonly enabled: boolean = mqttEnabled()
  private readonly timeoutMs: number = mqttConnectTimeoutMs()

  private mqtt: MqttModule | null = null
  private client: MqttClient | null = null
  private connecting: Promise<MqttClient | null> | null = null

  private serviceJwt = ''
  private serviceJwtExpAtMs = 0

  /**
   * 默认关闭时完全不加载 mqtt.js（架构 §7.5）。
   * 开启时也只加载库、不预建连接：启动阶段绝不能被 broker 拖住。
   */
  async onModuleInit(): Promise<void> {
    if (!this.enabled) {
      this.logger.log('mqtt_nudge_disabled (MQTT_ENABLED=false)')
      return
    }
    // tsconfig module=commonjs：动态 import 编译为按需 require，关闭时零加载
    const mod = (await import('mqtt')) as MqttModule & { default?: MqttModule }
    this.mqtt = mod.default ?? mod
    this.logger.log(`mqtt_nudge_ready url=${mqttBrokerUrl()} prefix=${mqttTopicPrefix()}`)
  }

  async onModuleDestroy(): Promise<void> {
    const client = this.client
    this.client = null
    this.connecting = null
    if (!client) return
    try {
      await this.withDeadline(Promise.resolve(client.end(true)), Math.min(this.timeoutMs, 200))
    } catch (err) {
      this.logger.warn('mqtt_nudge_close_failed', this.errText(err))
    }
  }

  /**
   * 发布 nudge。永不抛错、不要在此处 await 超过 timeoutMs。
   * 调用方固定使用 `void publish(deviceId)`，因此主链路 202 与之完全解耦。
   */
  async publish(deviceId: string): Promise<void> {
    if (!this.enabled || !deviceId) return
    const deadline = Date.now() + this.timeoutMs
    try {
      const client = await this.withDeadline(this.ensureConnected(), this.remaining(deadline))
      if (!client) return
      await this.withDeadline(
        Promise.resolve(client.publishAsync(nudgeTopic(deviceId), '1', { qos: 0, retain: false })),
        this.remaining(deadline)
      )
    } catch (err) {
      // 唯一允许的失败表达：一条 warn。不重试、不升级、不影响 202。
      this.logger.warn('mqtt_nudge_failed', this.errText(err))
    }
  }

  /** 已连直接用；并发 publish 共用同一个连接中的 Promise，避免重连风暴 */
  private async ensureConnected(): Promise<MqttClient | null> {
    if (this.client?.connected) return this.client
    if (this.connecting) return this.connecting
    if (!this.mqtt) return null // onModuleInit 未执行（如直接实例化的单测）
    this.connecting = this.connect()
    try {
      return await this.connecting
    } finally {
      this.connecting = null
    }
  }

  private async connect(): Promise<MqttClient | null> {
    const mqtt = this.mqtt
    if (!mqtt) return null
    try {
      const client = await mqtt.connectAsync(mqttBrokerUrl(), {
        username: mqttUsername(),
        password: this.signServiceJwt(),
        clientId: `album-backend-${randomUUID().slice(0, 8)}`,
        clean: true,
        reconnectPeriod: 0, // nudge 是尽力而为，断线不重试；下次 display 会再触发
        connectTimeout: this.timeoutMs,
        keepalive: 30
      })
      // 不注册 error 监听会让 mqtt.js 的异步错误变成未捕获异常，直接拖垮进程
      client.on('error', (err: Error) => this.logger.warn('mqtt_nudge_client_error', this.errText(err)))
      this.client = client
      return client
    } catch (err) {
      this.logger.warn('mqtt_nudge_connect_failed', this.errText(err))
      return null
    }
  }

  /** Service JWT 缓存：exp 前 30s 重签；密码与 EMQX 共用 JWT_SECRET */
  private signServiceJwt(): string {
    const now = Date.now()
    if (this.serviceJwt && now < this.serviceJwtExpAtMs - SERVICE_JWT_RENEW_MARGIN_S * 1000) {
      return this.serviceJwt
    }
    this.serviceJwt = signService()
    this.serviceJwtExpAtMs = now + SERVICE_JWT_TTL_S * 1000
    return this.serviceJwt
  }

  /** 单次等待不超过预算；被 race 掉的 Promise 仍由 race 持有 handler，不会 unhandled */
  private async withDeadline<T>(work: Promise<T> | T, timeoutMs: number): Promise<T> {
    let timer: ReturnType<typeof setTimeout> | undefined
    try {
      return await Promise.race([
        Promise.resolve(work),
        new Promise<T>((_resolve, reject) => {
          timer = setTimeout(() => reject(new Error('mqtt_nudge_timeout')), Math.max(1, timeoutMs))
        })
      ])
    } finally {
      if (timer !== undefined) clearTimeout(timer)
    }
  }

  private remaining(deadlineMs: number): number {
    return Math.max(1, deadlineMs - Date.now())
  }

  private errText(err: unknown): string {
    return err instanceof Error ? err.message : String(err)
  }
}
