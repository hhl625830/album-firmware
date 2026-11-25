/**
 * claim-throttle.mjs — 配对码猜解限流的端到端验收
 *
 * 为什么单独一个文件：这段逻辑的验收点是「并发/计数」而不是业务数据，
 * 塞进 e2e 会让那 189 条业务断言里混进一组状态机的时序用例，失败时不好定位。
 *
 * 服务端以 memory:// pglite 起，TRUST_PROXY=true 让 x-forwarded-for 生效 ——
 * 这样才能在同一台机器上模拟多个来源 IP（直连时 req.ip 恒为 127.0.0.1）。
 */
import { spawn } from 'node:child_process'
import path from 'node:path'

const PORT = Number(process.env.CLAIM_TEST_PORT || 8124)
const BASE = `http://127.0.0.1:${PORT}`
const CWD = path.resolve(import.meta.dirname, '..')

const PER_IP = 5 // 与 claim-throttle.ts 默认值一致；测试里显式钉死，防止默认值改动后结论漂移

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

async function api(p, opts = {}) {
  const headers = { 'content-type': 'application/json' }
  if (opts.token) headers.authorization = 'Bearer ' + opts.token
  if (opts.ip) headers['x-forwarded-for'] = opts.ip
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
  return { status: res.status, body, headers: res.headers }
}

/**
 * 一次注定失败的 claim（码不存在），用来消耗额度。
 * 用字母串而不是 '000000'：配对码只可能是 6 位数字，'abcdef' 永远不可能命中真码，
 * 不会出现「随机生成的码恰好是 000000 把用例搞红」的偶发。
 */
const badClaim = (ip) => api('/v1/devices/claim', { method: 'POST', ip, body: { code: 'abcdef', sn: 'SN-GUESS' } })

const server = spawn(process.execPath, ['dist/main.js'], {
  cwd: CWD,
  env: {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: 'memory://',
    STORAGE_DRIVER: 'local',
    STORAGE_DIR: path.join(CWD, 'var/objects-throttle-test'),
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'throttle-test-secret',
    STORAGE_SECRET: 'throttle-test-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    // 限流键来自 req.ip；只有显式打开 trust proxy，express 才会采纳 x-forwarded-for
    TRUST_PROXY: 'true',
    CLAIM_MAX_FAILS: String(PER_IP),
    CLAIM_GLOBAL_FAILS: '60',
    CLAIM_WINDOW_S: '600',
    CLAIM_GLOBAL_WINDOW_S: '600',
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

  /* ---------- 1. 每 IP 连续猜错达到上限即 429 ---------- */
  const login = await api('/v1/auth/wechat/login', { method: 'POST', ip: '10.0.0.1', body: { code: 'throttle-code-1' } })
  ok(login.status < 300 && !!login.body.token, '1.1 登录成功', login.status)

  const codes = []
  for (let i = 0; i < PER_IP; i++) codes.push(await badClaim('1.1.1.1'))
  ok(
    codes.every((r) => r.status === 404 && r.body.code === 'CLAIM_CODE_NOT_FOUND'),
    `${PER_IP} 次猜错都返回 404（不是 429，说明额度确实还没用完）`,
    codes.map((r) => r.status)
  )

  const blocked = await badClaim('1.1.1.1')
  ok(blocked.status === 429, '1.2 第 6 次猜错 → 429', blocked.status)
  ok(blocked.body.code === 'CLAIM_RATE_LIMITED', '1.3 错误码 CLAIM_RATE_LIMITED', blocked.body.code)
  const retryAfter = Number(blocked.headers.get('retry-after'))
  ok(retryAfter > 0 && retryAfter <= 600, '1.4 带 Retry-After 且不超过窗口', retryAfter)

  /* ---------- 2. 限流按 IP 隔离：被锁的 IP 不影响别人 ---------- */
  const cc1 = await api('/v1/devices/claim-code', { method: 'POST', token: login.body.token, ip: '10.0.0.1', body: {} })
  // Nest 的 POST 默认 201，这里两种都接受：断言点在「返回 6 位数字」而不是框架默认值
  ok(cc1.status < 300 && /^\d{6}$/.test(cc1.body.code || ''), '2.1 生成 6 位配对码', { status: cc1.status, code: cc1.body.code })

  const otherIp = await api('/v1/devices/claim', {
    method: 'POST',
    ip: '2.2.2.2',
    body: { code: cc1.body.code, sn: 'SN-THROTTLE-OK', name: '限流测试相框' }
  })
  ok(otherIp.status === 200, '2.2 另一个 IP 用正确码仍可配对（不是全局连坐）', otherIp.status)
  ok(!!otherIp.body.device_secret && otherIp.body.replayed === false, '2.3 返回 device_secret 且非重放')

  /* ---------- 3. 阻塞发生在查库之前：被限流时连「码存不存在」都问不到 ---------- */
  // 用刚被消费的真实码去打被锁 IP：若先查库会得到 409（码已被使用），
  // 说明限流只是「后置过滤」；这里要求 429，证明根本没走到 DB。
  const probe = await api('/v1/devices/claim', { method: 'POST', ip: '1.1.1.1', body: { code: cc1.body.code, sn: 'SN-PROBE' } })
  ok(probe.status === 429, '3.1 被锁 IP 打真实码仍 429（没有 409/404 的差分信号）', probe.status)

  /* ---------- 4. 成功不消耗额度 ---------- */
  for (let i = 0; i < 4; i++) await badClaim('3.3.3.3')
  const cc2 = await api('/v1/devices/claim-code', { method: 'POST', token: login.body.token, ip: '10.0.0.1', body: {} })
  const good = await api('/v1/devices/claim', {
    method: 'POST',
    ip: '3.3.3.3',
    body: { code: cc2.body.code, sn: 'SN-THROTTLE-OK-2', name: '第二台' }
  })
  ok(good.status === 200, '4.1 4 次猜错后仍可正常配对', good.status)
  // 成功那次在入口也占了一位，随后被退还 —— 所以现在还剩 1 次失败额度（第 5 次）
  const afterOne = await badClaim('3.3.3.3')
  ok(afterOne.status === 404, '4.2 成功后额度被退还：第 5 次猜错仍放行', afterOne.status)
  const afterTwo = await badClaim('3.3.3.3')
  ok(afterTwo.status === 429, '4.3 第 6 次才 429（上限是 5 次失败）', afterTwo.status)

  /* ---------- 5. 重新生成码会作废旧码（收敛猜解面） ---------- */
  const stale = await api('/v1/devices/claim-code', { method: 'POST', token: login.body.token, ip: '10.0.0.1', body: {} })
  const fresh = await api('/v1/devices/claim-code', { method: 'POST', token: login.body.token, ip: '10.0.0.1', body: {} })
  const useStale = await api('/v1/devices/claim', {
    method: 'POST',
    ip: '4.4.4.4',
    body: { code: stale.body.code, sn: 'SN-STALE' }
  })
  ok(
    useStale.status === 409 && useStale.body.code === 'CLAIM_CODE_EXPIRED',
    '5.1 旧码在生成新码后立即失效',
    { status: useStale.status, code: useStale.body.code }
  )
  const useFresh = await api('/v1/devices/claim', {
    method: 'POST',
    ip: '4.4.4.4',
    body: { code: fresh.body.code, sn: 'SN-FRESH' }
  })
  ok(useFresh.status === 200, '5.2 新码可用', useFresh.status)

  /* ---------- 6. 同码换 SN 重放仍被拒（原有语义没被限流改坏） ---------- */
  const replay = await api('/v1/devices/claim', {
    method: 'POST',
    ip: '5.5.5.5',
    body: { code: fresh.body.code, sn: 'SN-OTHER-DEVICE' }
  })
  ok(replay.status === 409 && replay.body.code === 'CLAIM_CODE_USED', '6.1 同码不同 SN → CLAIM_CODE_USED', {
    status: replay.status,
    code: replay.body.code
  })

  /* ---------- 7. 全局闸门：换 IP 也压总量 ---------- */
  // 全局上限 60；前面已消耗约 12 次，这里再打 60 次必然触顶。
  let globalHit = null
  for (let i = 0; i < 60 && !globalHit; i++) {
    const r = await badClaim(`9.9.${Math.floor(i / 250)}.${i % 250}`)
    if (r.status === 429) globalHit = r
  }
  ok(!!globalHit, '7.1 分布式换 IP 最终撞上全局闸门', globalHit && globalHit.status)
  if (globalHit) {
    ok(globalHit.body.message.includes('频繁'), '7.2 全局闸门文案与单 IP 区分', globalHit.body.message)
  }

  return true
}

let exitCode = 1
try {
  await run()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('claim-throttle 崩溃：', err)
  exitCode = 1
} finally {
  server.kill('SIGTERM')
  await new Promise((r) => setTimeout(r, 300))
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
