/**
 * claim-cross-household.mjs — P0-1 回归：SN 不能成为跨户夺机的凭据
 *
 * 背景：claim 曾按 SN 全局查设备后无条件改 household_id / secret_hash，
 * 而 SN 是 MAC 派生的顺序号（BLE 广播也带尾号），猜到 SN + 自己家的配对码
 * 就能把别人的相框连同命令通道、相册、OTA 一起划走。
 *
 * 验收点：
 *   1. 已绑在别户且未解绑 → 409 DEVICE_BOUND_TO_OTHER_HOUSEHOLD，受害者归属与凭据不变
 *   2. 同户同码同 SN 的重放仍可用（不能为了堵 P0 弄坏弱网重试）
 *   3. 原户解绑后允许换户转让（二手/家人代绑的产品路径保留）
 */
import { spawn } from 'node:child_process'
import path from 'node:path'

const PORT = Number(process.env.CLAIM_OWNER_TEST_PORT || 8125)
const BASE = `http://127.0.0.1:${PORT}`
const CWD = path.resolve(import.meta.dirname, '..')

let pass = 0
let fail = 0
const failures = []

function ok(cond, name, extra) {
  if (cond) {
    pass++
    console.log('  PASS ' + name)
  } else {
    fail++
    failures.push(name)
    console.log('  FAIL ' + name + (extra !== undefined ? '  → ' + JSON.stringify(extra) : ''))
  }
}
const eq = (a, b, name) => ok(JSON.stringify(a) === JSON.stringify(b), name, { got: a, want: b })

async function api(p, opts = {}) {
  const headers = { 'content-type': 'application/json' }
  if (opts.token) headers.authorization = 'Bearer ' + opts.token
  const res = await fetch(BASE + p, {
    method: opts.method || 'GET',
    headers,
    body: opts.body === undefined ? undefined : JSON.stringify(opts.body)
  })
  const text = await res.text()
  let body = null
  try {
    body = text ? JSON.parse(text) : null
  } catch {
    body = { raw: text }
  }
  return { status: res.status, body }
}

const server = spawn(process.execPath, ['dist/main.js'], {
  cwd: CWD,
  env: {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: 'memory://',
    STORAGE_DRIVER: 'local',
    STORAGE_DIR: path.join(CWD, 'var/objects-claim-owner-test'),
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'claim-owner-test-secret',
    STORAGE_SECRET: 'claim-owner-test-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    OTA_ADMIN_TOKEN: '',
    NODE_ENV: 'test'
  },
  stdio: ['ignore', 'pipe', 'pipe']
})

let serverLog = ''
server.stdout.on('data', (d) => (serverLog += d.toString()))
server.stderr.on('data', (d) => (serverLog += d.toString()))

async function waitReady() {
  for (let i = 0; i < 80; i++) {
    try {
      const r = await fetch(BASE + '/healthz')
      if (r.ok) return true
    } catch {
      /* 还没起来 */
    }
    await new Promise((r) => setTimeout(r, 250))
  }
  return false
}

async function run() {
  if (!(await waitReady())) throw new Error('服务未就绪：\n' + serverLog)

  const loginA = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'owner-code-a' } })
  const loginB = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'owner-code-b' } })
  ok(loginA.status < 300 && loginB.status < 300 && !!loginA.body.token && !!loginB.body.token, '1.1 两个家庭登录成功')

  /* A 户先绑走设备 */
  const ccA = await api('/v1/devices/claim-code', { method: 'POST', token: loginA.body.token, body: {} })
  ok(ccA.status < 300 && !!ccA.body.code, '1.2 A 户生成配对码', ccA.status)
  const claimA = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: ccA.body.code, sn: 'SN-CROSS-1', fw: 'v1', name: '客厅相框' }
  })
  eq(claimA.status, 200, '1.3 A 户绑定成功')
  const deviceId = claimA.body.device_id

  /* B 户拿自己家的码 + 猜到的 SN 抢绑 */
  const ccB = await api('/v1/devices/claim-code', { method: 'POST', token: loginB.body.token, body: {} })
  ok(ccB.status < 300 && !!ccB.body.code, '2.1 B 户生成配对码', ccB.status)
  const hijack = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: ccB.body.code, sn: 'SN-CROSS-1', name: '我的相框' }
  })
  eq(hijack.status, 409, '2.2 跨户未解绑的 SN 被拒')
  eq(hijack.body.code, 'DEVICE_BOUND_TO_OTHER_HOUSEHOLD', '2.3 错误码指明被绑他户')

  /* 受害者侧不能被改动：归属仍在 A，原 secret 仍能换令牌，B 户看不到设备 */
  const hhA = await api('/v1/households/me', { token: loginA.body.token })
  const hhB = await api('/v1/households/me', { token: loginB.body.token })
  eq(hhA.body.devices.length, 1, '2.4 A 户设备未被夺走')
  eq(hhA.body.devices[0].device_id, deviceId, '2.5 设备 ID 未变')
  eq(hhB.body.devices.length, 0, '2.6 B 户没有多出设备')
  const rotated = await api('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: claimA.body.device_secret }
  })
  eq(rotated.status, 200, '2.7 原 device_secret 未被覆盖')

  /* 弱网重放不能因为这条闸门坏掉 */
  const replay = await api('/v1/devices/claim', { method: 'POST', body: { code: ccA.body.code, sn: 'SN-CROSS-1' } })
  eq(replay.status, 200, '3.1 同户同码同 SN 重放仍成功')
  eq(replay.body.replayed, true, '3.2 重放仍被标记')
  eq(replay.body.device_id, deviceId, '3.3 重放不新建设备')

  /* 解绑后的转让路径保留 */
  const unbind = await api(`/v1/devices/${deviceId}/unbind`, { method: 'POST', token: loginA.body.token, body: {} })
  eq(unbind.status, 200, '4.1 A 户解绑成功')
  const ccB2 = await api('/v1/devices/claim-code', { method: 'POST', token: loginB.body.token, body: {} })
  ok(ccB2.status < 300 && !!ccB2.body.code, '4.2 B 户重新生成配对码', ccB2.status)
  const transfer = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: ccB2.body.code, sn: 'SN-CROSS-1' }
  })
  eq(transfer.status, 200, '4.3 解绑后允许换户转让')
  eq(transfer.body.device_id, deviceId, '4.4 转让复用同一台设备记录')
}

let exitCode = 1
try {
  await run()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('claim-cross-household 崩溃：', err)
  exitCode = 1
} finally {
  server.kill('SIGTERM')
  await new Promise((r) => setTimeout(r, 300))
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
