/**
 * claim-cross-household.mjs — P0-1 回归：SN 不能成为跨户夺机的凭据 + 命令跨户隔离
 *
 * 背景：claim 曾按 SN 全局查设备后无条件改 household_id / secret_hash，
 * 而 SN 是 MAC 派生的顺序号（BLE 广播也带尾号），猜到 SN + 自己家的配对码
 * 就能把别人的相框连同命令通道、相册、OTA 一起划走。
 *
 * 验收点（V1.7 追加 ⑤⑥⑦）：
 *   1. 已绑在别户且未解绑 → 409 DEVICE_BOUND_TO_OTHER_HOUSEHOLD，受害者归属与凭据不变
 *   2. 同户同码同 SN 的重放仍可用（不能为了堵 P0 弄坏弱网重试）
 *   3. 原户解绑后允许换户转让（二手/家人代绑的产品路径保留）
 *   4. 解绑会**作废本机未执行命令**（旧户 pending 不再可执行；DB 级断言在服务退出后做）
 *   5. claim 成功后存在一条 `purge_all`（双保险：设备本地缓存也要清）
 *   6. 新户设备拉命令时**只拿到新户命令**，旧户那条 show_assets 一条都不出现
 *
 * 为什么最后要"起一个文件版 pglite、退出后再打开来查"：
 * 「作废」的语义是 `expires_at = now()`，它在 HTTP 面上只能观测到"投不出来"，
 * 观测不到"那一行确实被改了"。设计 §5.2 T25 的验收条目是 `count=0`，
 * 所以这里直连库把那一行读出来 —— 否则这条断言只是同义反复。
 */
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const PORT = Number(process.env.CLAIM_OWNER_TEST_PORT || 8125)
const BASE = `http://127.0.0.1:${PORT}`
const CWD = path.resolve(import.meta.dirname, '..')
const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-pglite-claim-'))
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-obj-claim-'))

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
function redteam(id, method, p, status, verdict) {
  console.log(`REDTEAM ${id} ${method} ${p} ${status} ${verdict}`)
}

async function api(p, opts = {}) {
  const headers = { 'content-type': 'application/json' }
  if (opts.token) headers.authorization = 'Bearer ' + opts.token
  if (opts.device) headers.authorization = 'Device ' + opts.device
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

function fakeImage(seed, size = 800) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i++) buf[i] = h[i % h.length] ^ (i & 0xff)
  return buf
}

const server = spawn(process.execPath, ['dist/main.js'], {
  cwd: CWD,
  env: {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: DB_DIR,
    STORAGE_DRIVER: 'local',
    STORAGE_DIR,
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

function stopServer() {
  return new Promise((resolve) => {
    if (server.exitCode !== null) return resolve()
    server.once('exit', () => resolve())
    server.kill('SIGTERM')
    setTimeout(() => resolve(), 8000)
  })
}

/* 断言用上下文：run() 里填，服务退出后 verifyPersisted() 读 */
const S = {}

async function run() {
  if (!(await waitReady())) throw new Error('服务未就绪：\n' + serverLog)

  const loginA = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'owner-code-a' } })
  const loginB = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'owner-code-b' } })
  ok(loginA.status < 300 && loginB.status < 300 && !!loginA.body.token && !!loginB.body.token, '1.1 两个家庭登录成功')
  S.hhA = loginA.body.household_id
  S.hhB = loginB.body.household_id

  /* A 户先绑走设备 */
  const ccA = await api('/v1/devices/claim-code', { method: 'POST', token: loginA.body.token, body: {} })
  ok(ccA.status < 300 && !!ccA.body.code, '1.2 A 户生成配对码', ccA.status)
  const claimA = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: ccA.body.code, sn: 'SN-CROSS-1', fw: 'v1', name: '客厅相框' }
  })
  eq(claimA.status, 200, '1.3 A 户绑定成功')
  const deviceId = claimA.body.device_id
  const deviceTokenA = claimA.body.token

  /* B 户拿自己家的码 + 猜到的 SN 抢绑 */
  const ccB = await api('/v1/devices/claim-code', { method: 'POST', token: loginB.body.token, body: {} })
  ok(ccB.status < 300 && !!ccB.body.code, '2.1 B 户生成配对码', ccB.status)
  const hijack = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: ccB.body.code, sn: 'SN-CROSS-1', name: '我的相框' }
  })
  eq(hijack.status, 409, '2.2 跨户未解绑的 SN 被拒')
  eq(hijack.body.code, 'DEVICE_BOUND_TO_OTHER_HOUSEHOLD', '2.3 错误码指明被绑他户')
  redteam('claim_other_household', 'POST', '/v1/devices/claim', hijack.status, 'DENY(跨户夺机)')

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

  /* ---------- 3.5 旧户先有一条待执行命令（后面要验证它被作废） ---------- */
  const L0 = fakeImage('claim:L0', 1000)
  const L1 = fakeImage('claim:L1', 700)
  const L2 = fakeImage('claim:L2', 400)
  const sha = createHash('sha256').update(Buffer.concat([L0, L1, L2])).digest('hex')
  const ticket = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: loginA.body.token,
    body: {
      content_sha256: sha,
      bytes: L0.length + L1.length + L2.length,
      captured_at: '2025-08-11T10:22:31Z',
      layers: [
        { layer: 'L0', width: 1024, height: 768 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ]
    }
  })
  ok(ticket.status < 300, '3.4 A 户申请上传票据', ticket.status)
  const etags = {}
  for (const put of ticket.body.puts) {
    const bytes = put.layer === 'L0' ? L0 : put.layer === 'L1' ? L1 : L2
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: bytes })
    etags[put.layer] = res.headers.get('etag')
  }
  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, {
    method: 'POST',
    token: loginA.body.token,
    body: { upload_id: ticket.body.upload_id, etags }
  })
  eq(confirm.body.upload_status, 'verified', '3.5 资产 verified（display 只接受 verified）')

  const disp = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token: loginA.body.token,
    body: { asset_id: ticket.body.asset_id }
  })
  eq(disp.status, 202, '3.6 A 户下发命令成功')
  S.oldCommandId = disp.body.command_id

  const pendingA = await api('/v1/devices/pending', { device: deviceTokenA })
  const oldCmd = (pendingA.body.commands || []).find((c) => c.command_id === S.oldCommandId)
  ok(!!oldCmd && oldCmd.type === 'show_assets', '3.7 旧户待执行队列里确实有这条 show_assets')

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

  /* ---------- 5. 新户只拿到新户命令 + 存在 purge_all ---------- */
  const pendingB = await api('/v1/devices/pending', { device: transfer.body.token })
  eq(pendingB.status, 200, '5.1 新户设备能拉命令')
  const types = (pendingB.body.commands || []).map((c) => c.type)
  eq(types, ['purge_all'], '5.2 只返回一条 purge_all（旧户命令一条都不出现）')
  ok(
    !(pendingB.body.commands || []).some((c) => c.command_id === S.oldCommandId),
    '5.3 旧户那条 show_assets 的 command_id 不在新户列表里'
  )
  eq((pendingB.body.commands || [])[0]?.asset_ids, [], '5.4 purge_all 不带 asset_ids（固件按类型执行）')

  /* 新户自己下发命令后，旧命令依然不出现 */
  const dispB = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token: loginB.body.token,
    body: { asset_id: ticket.body.asset_id }
  })
  eq(dispB.status, 404, '5.5 新户不能用旧户的 asset_id 下发（照片属户不属人）')
  redteam('display_foreign_asset', 'POST', `/v1/devices/${deviceId}/display`, dispB.status, 'DENY(跨户资产)')
}

/**
 * 服务退出后直连库做 DB 级断言（T25 验收条目 ①「旧户 pending 被作废」）。
 * 「作废」= `expires_at` 被推到过去且 `acked_at` 仍为空（我们不伪造回执）。
 */
async function verifyPersisted() {
  const { PGlite } = await import('@electric-sql/pglite')
  const db = new PGlite(DB_DIR)
  await db.waitReady
  const q = async (sql, params = []) => (await db.query(sql, params)).rows

  const row = (
    await q('SELECT acked_at, expires_at, household_id FROM pending_commands WHERE id = $1', [S.oldCommandId])
  )[0]
  ok(!!row, '6.1 旧命令行仍在（只作废、不删行，可追溯）')
  eq(row?.acked_at, null, '6.2 不伪造 ack（设备根本没执行）')
  ok(
    row && new Date(row.expires_at).getTime() <= Date.now(),
    '6.3 解绑把旧户命令的 expires_at 推到过去（作废生效）',
    row && { expires_at: row.expires_at, now: new Date().toISOString() }
  )
  const liveOld = await q(
    `SELECT count(*)::int AS n FROM pending_commands
      WHERE household_id = $1 AND acked_at IS NULL AND expires_at > now()`,
    [S.hhA]
  )
  eq(liveOld[0].n, 0, '6.4 旧户可执行 pending = 0（T25 验收 ①）')

  const purge = await q(
    `SELECT count(*)::int AS n FROM pending_commands WHERE household_id = $1 AND type = 'purge_all'`,
    [S.hhB]
  )
  eq(purge[0].n, 1, '6.5 新户有且只有一条 purge_all（T25 验收 ③）')

  const cross = await q(
    `SELECT count(*)::int AS n FROM pending_commands WHERE household_id = $1 AND device_id IS NOT NULL`,
    [S.hhA]
  )
  eq(cross[0].n >= 1, true, '6.6 旧户命令行还在自己名下（没有被搬到新户）')

  await db.close()
}

let exitCode = 1
try {
  await run()
  await stopServer()
  await verifyPersisted()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('claim-cross-household 崩溃：', err)
  exitCode = 1
} finally {
  await stopServer()
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
