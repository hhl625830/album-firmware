/**
 * bind-by-qr.mjs — P0-0 回归：小程序扫码即绑定（设备可尚未联网）
 *
 * 背景：现有 claim 由设备发起、要求 6 位码、且必须先有网 —— Wi-Fi 一挂归属就定不下来，
 * 用户前面全白做。bind-by-qr 把「定归属」挪到手机侧，设备还停在二维码页就能绑。
 *
 * 验收点：
 *   1. 已登录 + sn（+ nonce）即可建归属，无需 6 位码、无需设备联网
 *   2. 同户重复调用幂等：同一 device_id，重新下发可用 secret
 *   3. 跨户闸门与 claim 一致：已绑别户且未解绑 → 409
 *   4. 解绑后允许换户转让，复用同一台设备记录
 *   5. 形状校验：sn / nonce 非法一律 400，不猜不修
 *   6. 无会话 → 401（这条通道必须有身份，否则等于公开绑机）
 */
import { spawn } from 'node:child_process'
import path from 'node:path'

const PORT = Number(process.env.BIND_QR_TEST_PORT || 8126)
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
    STORAGE_DIR: path.join(CWD, 'var/objects-bind-qr-test'),
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'bind-qr-test-secret',
    STORAGE_SECRET: 'bind-qr-test-secret',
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

  const loginA = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'bindqr-a' } })
  const loginB = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'bindqr-b' } })
  ok(loginA.status < 300 && loginB.status < 300, '0.1 两个家庭登录成功')

  /* ---- 1. 无会话必须拒绝 ---- */
  const anon = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    body: { sn: 'SN-QR-1', nonce: 'a1b2c3d4e5f60718' }
  })
  eq(anon.status, 401, '1.1 未登录被拒')

  /* ---- 2. 形状校验：不猜不修 ---- */
  const badSn = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    token: loginA.body.token,
    body: { sn: 'SN QR/1', nonce: 'a1b2c3d4e5f60718' }
  })
  eq(badSn.status, 400, '2.1 非法 sn 被拒')
  eq(badSn.body.code, 'INVALID_SN', '2.2 错误码指明 sn')

  const shortSn = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    token: loginA.body.token,
    body: { sn: 'A1', nonce: 'a1b2c3d4e5f60718' }
  })
  eq(shortSn.status, 400, '2.3 过短 sn 被拒')

  const badNonce = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    token: loginA.body.token,
    body: { sn: 'SN-QR-1', nonce: 'ZZZZ' }
  })
  eq(badNonce.status, 400, '2.4 非法 nonce 被拒')
  eq(badNonce.body.code, 'INVALID_NONCE', '2.5 错误码指明 nonce')

  /* ---- 3. 正常绑定：不需要设备联网、不需要 6 位码 ---- */
  const bindA = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    token: loginA.body.token,
    body: { sn: 'SN-QR-1', nonce: 'a1b2c3d4e5f60718', fw: 'v1.0.0', name: '客厅相框' }
  })
  eq(bindA.status, 200, '3.1 A 户扫码绑定成功')
  ok(!!bindA.body.device_id && !!bindA.body.device_secret, '3.2 返回 device_id + device_secret')
  ok(!!bindA.body.token, '3.3 同时下发设备令牌')
  const deviceId = bindA.body.device_id

  const hhA = await api('/v1/households/me', { token: loginA.body.token })
  eq(hhA.body.devices.length, 1, '3.4 A 户名下出现这台相框')
  eq(hhA.body.devices[0].name, '客厅相框', '3.5 名字按请求写入')

  /* secret 真能用：换令牌 */
  const rot1 = await api('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: bindA.body.device_secret }
  })
  eq(rot1.status, 200, '3.6 下发的 secret 可换令牌')

  /* ---- 4. 同户幂等重放：设备没收到凭据时会重试 ---- */
  const bindA2 = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    token: loginA.body.token,
    body: { sn: 'SN-QR-1', nonce: 'b1b2c3d4e5f60718' }
  })
  eq(bindA2.status, 200, '4.1 同户重复调用成功')
  eq(bindA2.body.device_id, deviceId, '4.2 复用同一台设备记录')
  ok(bindA2.body.device_secret !== bindA.body.device_secret, '4.3 重新下发新 secret')

  const rot2 = await api('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: bindA2.body.device_secret }
  })
  eq(rot2.status, 200, '4.4 新 secret 可用')

  const rotOld = await api('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: bindA.body.device_secret }
  })
  eq(rotOld.status, 401, '4.5 旧 secret 已作废')

  /* ---- 5. 跨户闸门：知道 SN 也夺不走 ---- */
  const hijack = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    token: loginB.body.token,
    body: { sn: 'SN-QR-1', nonce: 'c1b2c3d4e5f60718' }
  })
  eq(hijack.status, 409, '5.1 B 户抢绑被拒')
  eq(hijack.body.code, 'DEVICE_BOUND_TO_OTHER_HOUSEHOLD', '5.2 错误码指明被绑他户')

  const hhA2 = await api('/v1/households/me', { token: loginA.body.token })
  const hhB = await api('/v1/households/me', { token: loginB.body.token })
  eq(hhA2.body.devices.length, 1, '5.3 A 户设备未被夺走')
  eq(hhB.body.devices.length, 0, '5.4 B 户没有多出设备')

  const rotAfter = await api('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: bindA2.body.device_secret }
  })
  eq(rotAfter.status, 200, '5.5 受害者凭据未被覆盖')

  /* ---- 6. 解绑后转让：二手/家人代绑的产品路径 ---- */
  const unbind = await api(`/v1/devices/${deviceId}/unbind`, {
    method: 'POST',
    token: loginA.body.token,
    body: {}
  })
  eq(unbind.status, 200, '6.1 A 户解绑成功')

  const transfer = await api('/v1/devices/bind-by-qr', {
    method: 'POST',
    token: loginB.body.token,
    body: { sn: 'SN-QR-1', nonce: 'd1b2c3d4e5f60718' }
  })
  eq(transfer.status, 200, '6.2 解绑后 B 户可绑定')
  eq(transfer.body.device_id, deviceId, '6.3 转让复用同一台设备记录')
}

let exitCode = 1
try {
  await run()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('bind-by-qr 崩溃：', err)
  exitCode = 1
} finally {
  server.kill('SIGTERM')
  await new Promise((r) => setTimeout(r, 300))
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
