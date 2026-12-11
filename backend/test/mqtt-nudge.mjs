/**
 * mqtt-nudge.mjs — T02 后端 nudge publisher 单测（node:test，沿用本仓库 .mjs 测试风格）
 *
 * 覆盖四条硬约束：
 *   1. MQTT_ENABLED=false → 零连接、publish 空操作；
 *   2. broker 不可用 → 只记 warn、不抛错，display 主链路照样返回 202 语义；
 *   3. topic/payload 极简，不含 asset_id / URL / household_id / generation；
 *   4. signDevice 扩展 claim 后 verifyToken 仍通过，历史 token 继续有效。
 *
 * 说明：dist 是 CommonJS（tsconfig module=commonjs），ESM 测试侧用 createRequire 取模块。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'

const require = createRequire(import.meta.url)
require('reflect-metadata')
const { MqttNudgeService } = require('../dist/mqtt/mqtt-nudge.service.js')
const { MqttModule } = require('../dist/mqtt/mqtt.module.js')
const { CommandService } = require('../dist/command/command.service.js')
const tokens = require('../dist/common/tokens.js')
const mqttConfig = require('../dist/mqtt/mqtt.config.js')

const BASE_ENV = { ...process.env }

function restoreEnv() {
  for (const key of Object.keys(process.env)) {
    if (!(key in BASE_ENV)) delete process.env[key]
  }
  for (const [key, value] of Object.entries(BASE_ENV)) {
    if (value === undefined) delete process.env[key]
    else process.env[key] = value
  }
}

/** 只记录日志、不打印到 stderr，避免"只有 warn"的断言被框架自身输出干扰 */
function silentLogger(target) {
  const logs = { log: [], warn: [], error: [], debug: [], verbose: [] }
  target.logger = {
    log: (...a) => logs.log.push(a),
    warn: (...a) => logs.warn.push(a),
    error: (...a) => logs.error.push(a),
    debug: (...a) => logs.debug.push(a),
    verbose: (...a) => logs.verbose.push(a)
  }
  return logs
}

test('1. 默认关闭：不加载 mqtt.js、不建连接、publish 空操作', async () => {
  const mqttPath = require.resolve('mqtt')
  const hadCache = Object.prototype.hasOwnProperty.call(require.cache, mqttPath)
  const oldCache = require.cache[mqttPath]
  delete process.env.MQTT_ENABLED
  try {
    assert.equal(mqttConfig.mqttEnabled(), false, 'MQTT_ENABLED 缺省即 false')
    const service = new MqttNudgeService()
    const logs = silentLogger(service)
    await service.onModuleInit()

    assert.equal(service.client, null, '未创建 MQTT 客户端')
    assert.equal(service.mqtt, null, '未加载 mqtt.js 模块')
    assert.equal(require.cache[mqttPath], undefined, 'require.cache 里没有 mqtt.js')

    let published = 0
    service.client = {
      connected: true,
      publishAsync: async () => {
        published++
      }
    }
    await service.publish('dev-offline')
    assert.equal(published, 0, '关闭态 publish 必须是空操作')
    assert.deepEqual(logs.warn, [])
    await service.onModuleDestroy()
  } finally {
    if (hadCache) require.cache[mqttPath] = oldCache
    else delete require.cache[mqttPath]
    restoreEnv()
  }
})

test('2. broker 不可用：publish 只 warn 不抛；display 仍然返回 202 语义', async () => {
  process.env.MQTT_ENABLED = 'true'
  process.env.MQTT_BROKER_URL = 'mqtt://127.0.0.1:1'
  process.env.MQTT_CONNECT_TIMEOUT_MS = '300'
  try {
    const service = new MqttNudgeService()
    const logs = silentLogger(service)
    await service.onModuleInit()

    const started = Date.now()
    await service.publish('dev-down')
    const elapsed = Date.now() - started
    assert.ok(elapsed < 800, `publish 应在 300ms 预算附近返回，实际 ${elapsed}ms`)
    assert.ok(logs.warn.length > 0, '失败必须留下 warn')
    assert.deepEqual(logs.error, [], '不允许打 error 或抛异常')

    // 主链路：假 DB + 真实 publisher，验证 display 的返回值不受 broker 故障影响
    const q = async (sql) => {
      if (sql.includes('SELECT id, last_seen_at')) return [{ id: 'dev-down', last_seen_at: null }]
      if (sql.includes('SELECT id FROM assets')) return [{ id: 'asset-1' }]
      if (sql.includes('FROM pending_commands')) return []
      if (sql.includes('UPDATE devices SET cmd_generation')) return [{ cmd_generation: '1' }]
      // V1.8 起 display 的返回值带服务端受理时刻 created_at（晚到 ack 的时间栅栏），
      // 假 DB 必须把 INSERT ... RETURNING 的那一行还回去，否则这里会 TypeError。
      if (sql.includes('INSERT INTO pending_commands')) return [{ created_at: new Date() }]
      return []
    }
    const command = new CommandService({ tx: async (fn) => fn(q) }, {}, service)
    const t0 = Date.now()
    const result = await command.display('hh-1', 'dev-down', { asset_id: 'asset-1' })
    assert.ok(Date.now() - t0 < 200, 'display 不得等待 nudge')
    assert.equal(result.accepted, true)
    assert.equal(result.duplicate, false)
    await service.onModuleDestroy()
  } finally {
    restoreEnv()
  }
})

test('3. nudge topic / payload 极简，不含任何业务敏感字段', async () => {
  process.env.MQTT_ENABLED = 'true'
  process.env.MQTT_TOPIC_PREFIX = 'album/v1/devices'
  try {
    assert.equal(mqttConfig.nudgeTopic('dev-uuid-1'), 'album/v1/devices/dev-uuid-1/cmd-nudge')
    const service = new MqttNudgeService()
    silentLogger(service)
    const published = []
    // 已连接态注入：直接验证 publish 发出的报文，不需要真实 broker
    service.client = {
      connected: true,
      publishAsync: async (topic, payload, opts) => {
        published.push({ topic, payload, opts })
      }
    }
    await service.publish('dev-uuid-1')

    assert.equal(published.length, 1)
    const { topic, payload, opts } = published[0]
    assert.equal(topic, 'album/v1/devices/dev-uuid-1/cmd-nudge')
    assert.equal(payload, '1')
    assert.deepEqual(opts, { qos: 0, retain: false })

    const wire = `${topic}|${payload}`
    for (const secret of ['asset-', 'http', 'hh-', 'household', 'generation', 'turn_id', 'image/jpeg']) {
      assert.ok(!wire.includes(secret), `报文中不得出现 ${secret}`)
    }
  } finally {
    restoreEnv()
  }
})

test('4. signDevice 新 claim 向后兼容：verifyToken 只校验 typ', () => {
  const oldSecret = process.env.JWT_SECRET
  process.env.JWT_SECRET = 'nudge-unit-secret'
  try {
    const { token } = tokens.signDevice('dev-1', 'hh-1')
    const claims = tokens.verifyToken(token, 'device')
    assert.equal(claims.typ, 'device')
    assert.equal(claims.did, 'dev-1')
    assert.equal(claims.hh, 'hh-1')
    assert.equal(claims.iss, 'album')
    assert.deepEqual(claims.acl, { sub: ['album/v1/devices/dev-1/cmd-nudge'], pub: [] })

    // 历史 token（无 iss / acl）必须继续通过；verifyToken 不得校验新 claim
    const legacy = tokens.signRaw({ typ: 'device', did: 'dev-old', hh: 'hh-old' }, 60)
    const legacyClaims = tokens.verifyToken(legacy, 'device')
    assert.equal(legacyClaims.did, 'dev-old')
    assert.equal(legacyClaims.iss, undefined)

    const service = tokens.verifyToken(tokens.signService(), 'service')
    assert.equal(service.did, 'album-backend')
    assert.equal(service.iss, 'album')
    assert.deepEqual(service.acl, { sub: [], pub: ['album/v1/devices/+/cmd-nudge'] })
    assert.equal(service.exp - service.iat, 300)
  } finally {
    if (oldSecret === undefined) delete process.env.JWT_SECRET
    else process.env.JWT_SECRET = oldSecret
  }
})

test('5. duplicate 分支同样发 nudge（旧 nudge 可能丢了，重发幂等）', async () => {
  const seen = []
  const nudge = {
    publish: (deviceId) => {
      seen.push(deviceId)
      return Promise.resolve()
    }
  }
  const q = async (sql) => {
    if (sql.includes('SELECT id, last_seen_at')) return [{ id: 'dev-dup', last_seen_at: null }]
    if (sql.includes('SELECT id FROM assets')) return [{ id: 'asset-1' }]
    if (sql.includes('FROM pending_commands')) {
      return [
        {
          id: 'cmd-1',
          generation: '3',
          payload: { asset_ids: ['asset-1'], display_policy: 'single' },
          expires_at: new Date(Date.now() + 60_000).toISOString(),
          created_at: new Date().toISOString()
        }
      ]
    }
    return []
  }
  const command = new CommandService({ tx: async (fn) => fn(q) }, {}, nudge)
  const result = await command.display('hh-1', 'dev-dup', { asset_id: 'asset-1' })
  await new Promise((resolve) => setImmediate(resolve))
  assert.equal(result.duplicate, true)
  assert.deepEqual(seen, ['dev-dup'], 'duplicate 也必须触发 nudge')
})

test('6. MqttModule 全局 providers / exports 都含 MqttNudgeService', () => {
  const providers = Reflect.getMetadata('providers', MqttModule) || []
  const exportsList = Reflect.getMetadata('exports', MqttModule) || []
  assert.ok(providers.includes(MqttNudgeService))
  assert.ok(exportsList.includes(MqttNudgeService))
  const globals = Reflect.getMetadata('__module:global__', MqttModule)
  assert.equal(globals, true)
})
