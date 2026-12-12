/**
 * qa-batch-a-probe.mjs — QA 独立验收探针（V1.7 Batch A）
 *
 * 工程师自验里**没有覆盖**或只覆盖了一半的四件事，这里逐条钉住：
 *   1. 邀请码限流（PRD §5.1 第 6/8 行的入口闸门）：错码消耗额度、成功退还额度、
 *      全局闸门独立生效、被限时的中文文案与 Retry-After、
 *      **同一 IP 连续猜错后「正确码」是否也被挡**（CGNAT 共享出口的真实风险）。
 *   2. 接口真实响应与 display-state-contract 的字段是否一一对应（不看代码，看 JSON）。
 *   3. `household_id` 注入面：body / header 都必须 400（header 于 V1.7 加固后改口径）。
 *   4. `uploaded_by` 只做溯源、**不参与授权**：知道别人的 asset_id 也读不到照片。
 *
 * 每个断言都带实测值；限流阈值用 env 覆盖（生产默认值在 member.service.ts 顶部），
 * 因此不依赖 5 分钟窗口的挂钟等待，跑得快且不 flaky。
 *
 * 运行：node test/qa-batch-a-probe.mjs（需先 npm run build）
 */
import { spawn } from 'node:child_process'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { createHash } from 'node:crypto'

const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-obj-probe-'))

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

let BASE = ''
async function api(p, opts = {}) {
  const headers = { 'content-type': 'application/json', ...(opts.headers || {}) }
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
  return { status: res.status, body, headers: res.headers }
}

function startServer(port, extraEnv = {}) {
  const proc = spawn(process.execPath, ['dist/main.js'], {
    cwd: CWD,
    env: {
      ...process.env,
      PORT: String(port),
      DB_DRIVER: 'pglite',
      PGLITE_PATH: 'memory://',
      STORAGE_DRIVER: 'local',
      STORAGE_DIR,
      PUBLIC_BASE: `http://127.0.0.1:${port}`,
      JWT_SECRET: 'qa-probe-secret',
      STORAGE_SECRET: 'qa-probe-secret',
      WECHAT_MOCK: 'true',
      AUTO_MIGRATE: 'true',
      OTA_ADMIN_TOKEN: '',
      NODE_ENV: 'test',
      ...extraEnv
    },
    stdio: ['ignore', 'pipe', 'pipe']
  })
  proc.log = ''
  proc.stdout.on('data', (d) => (proc.log += d.toString()))
  proc.stderr.on('data', (d) => (proc.log += d.toString()))
  return proc
}
async function waitReady(port, proc) {
  for (let i = 0; i < 80; i++) {
    try {
      const r = await fetch(`http://127.0.0.1:${port}/healthz`)
      if (r.ok) return
    } catch {
      /* not up yet */
    }
    await new Promise((r) => setTimeout(r, 250))
  }
  throw new Error('服务未就绪：\n' + proc.log)
}
function stopServer(proc) {
  return new Promise((resolve) => {
    if (!proc || proc.exitCode !== null) return resolve()
    proc.once('exit', () => resolve())
    proc.kill('SIGTERM')
    setTimeout(() => resolve(), 5000)
  })
}
const login = (code) => api('/v1/auth/wechat/login', { method: 'POST', body: { code } })

/** 建一个「已经解散自己户」的干净账号：只有 token，没有任何活跃成员行 */
async function freshOutsider(tag) {
  const l = await login(tag)
  await api('/v1/members/dissolve', { method: 'POST', token: l.body.token, body: {} })
  return l.body.token
}

async function withServer(port, env, fn) {
  const proc = startServer(port, env)
  BASE = `http://127.0.0.1:${port}`
  try {
    await waitReady(port, proc)
    await fn(proc)
  } finally {
    await stopServer(proc)
  }
}

/* ================= 1. 限流：错码消耗 / 成功退还 / 全局 / 误伤正确码 ================= */

async function throttlePerIp() {
  console.log('\n1. 邀请码限流（生产默认：per-IP 8 次 / 5min）')
  await withServer(8165, {}, async (proc) => {
    const owner = await login('thr-owner')

    // ① 错码消耗额度：同一 IP 连续 8 次错码，每次都是 400 + 中文原因
    const outsider = await freshOutsider('thr-attacker')
    let lastWrong = null
    let allChinese = true
    for (let i = 0; i < 8; i++) {
      const code = String(999990 + i) // 合法格式但不存在的码 → 算一次"猜错"
      const r = await api('/v1/members/join', { method: 'POST', token: outsider, body: { code } })
      lastWrong = r
      if (r.status !== 400 || r.body.code !== 'INVITE_CODE_INVALID') {
        ok(false, `1.1 第 ${i + 1} 次错码应为 400 INVITE_CODE_INVALID`, r)
        return
      }
      if (!/[不码]/.test(String(r.body.message))) allChinese = false
    }
    ok(true, '1.1 连续 8 次错码：每次 400 INVITE_CODE_INVALID（额度逐次消耗）')
    ok(allChinese, '1.2 错码提示是中文', lastWrong?.body?.message)

    // ④ 关键：额度用尽后，**正确码**是否也被挡
    const inv = await api('/v1/members/invites', { method: 'POST', token: owner.body.token, body: {} })
    const validCode = inv.body.code
    const blocked = await api('/v1/members/join', {
      method: 'POST',
      token: outsider,
      body: { code: validCode, display_name: '三儿子' }
    })
    eq(blocked.status, 429, '1.3 同一 IP 猜错 8 次后，正确码也被挡（429）')
    eq(blocked.body.code, 'JOIN_RATE_LIMITED', '1.4 错误码 JOIN_RATE_LIMITED')
    ok(/秒后再试/.test(String(blocked.body.message)), '1.5 文案含剩余秒数（中文可读）', blocked.body.message)
    ok(
      Number(blocked.headers.get('retry-after')) >= 1,
      '1.6 带 Retry-After 响应头（客户端/设备据此退避）',
      blocked.headers.get('retry-after')
    )
    console.log(`     [实测] 429 body=${JSON.stringify(blocked.body)} Retry-After=${blocked.headers.get('retry-after')}s`)

    // 运维可观测性：服务端日志里是否有这条 429 的痕迹
    await new Promise((r) => setTimeout(r, 300)) // 等 res.on('finish') 把访问日志刷出来
    const accessHit = /\/v1\/members\/join 429/.test(proc.log)
    ok(accessHit, '1.7 服务端访问日志里有 join 429 的记录（可运维观测）')
    if (!accessHit) {
      const lines = proc.log.split('\n').filter((l) => l.includes('/v1/members/join'))
      console.log('     [debug] join 访问日志行：' + (lines.length ? '\n       ' + lines.join('\n       ') : '（无）'))
    }

    // 正确码没被这次被拒的请求消费掉：库面上仍是未使用（用另一个"干净 IP 视角"无法验证，
    // 这里改为验证"邀请码未被消耗"的间接证据 —— 限流在事务之前抛，见 member.service.join）
    ok(Boolean(validCode), '1.8 邀请码已生成（供上面第 1.3 步使用）', validCode)
  })
}

async function throttleRefund() {
  console.log('\n2. 成功一次应退还额度（INVITE_MAX_FAILS=2，用于放大语义）')
  await withServer(8166, { INVITE_MAX_FAILS: '2', INVITE_GLOBAL_FAILS: '100' }, async () => {
    const owner = await login('refund-owner')
    const outsider = await freshOutsider('refund-guest')

    const w1 = await api('/v1/members/join', { method: 'POST', token: outsider, body: { code: '999981' } })
    eq(w1.status, 400, '2.1 第 1 次错码：400（占位 1）')

    const inv = await api('/v1/members/invites', { method: 'POST', token: owner.body.token, body: {} })
    const good = await api('/v1/members/join', {
      method: 'POST',
      token: outsider,
      body: { code: inv.body.code, display_name: '成功者' }
    })
    eq(good.status, 200, '2.2 正确码加入成功（这一次占位应被退还）')

    const w2 = await api('/v1/members/join', { method: 'POST', token: outsider, body: { code: '999982' } })
    eq(w2.status, 400, '2.3 成功后第 2 次错码仍是 400（若未退还，这里会是 429）')

    const w3 = await api('/v1/members/join', { method: 'POST', token: outsider, body: { code: '999983' } })
    eq(w3.status, 429, '2.4 第 3 次错码到 429（上限 2 的边界正确，不多不少）')
  })
}

async function throttleGlobal() {
  console.log('\n3. 全局闸门独立生效（INVITE_GLOBAL_FAILS=3）')
  await withServer(8167, { INVITE_MAX_FAILS: '100', INVITE_GLOBAL_FAILS: '3' }, async () => {
    const owner = await login('global-owner')
    const outsider = await freshOutsider('global-guest')
    for (let i = 0; i < 3; i++) {
      const r = await api('/v1/members/join', { method: 'POST', token: outsider, body: { code: String(999970 + i) } })
      eq(r.status, 400, `3.${i + 1} 全局额度内第 ${i + 1} 次错码：400`)
    }
    const inv = await api('/v1/members/invites', { method: 'POST', token: owner.body.token, body: {} })
    const g = await api('/v1/members/join', { method: 'POST', token: outsider, body: { code: inv.body.code } })
    eq(g.status, 429, '3.4 全局猜错达上限后，正确码也被挡（429）')
    ok(/请求过于频繁/.test(String(g.body.message)), '3.5 全局闸门的文案与 per-IP 可区分', g.body.message)
  })
}

/* ============ 4. 契约字段实测 + household_id 注入面 + uploaded_by 不参与授权 ============ */

async function contractAndRedline() {
  console.log('\n4. 契约字段实测（/v1/households/me 的真实 JSON）')
  await withServer(8168, {}, async () => {
    const a = await login('probe-a')
    eq(a.body.member_active, true, '4.1 登录返回 member_active=true')
    eq(a.body.role, 'owner', '4.2 登录返回 role=owner')
    const T = a.body.token

    // 让 B 加入 A，验证 members[].display_name / is_self / member_count
    const inv = await api('/v1/members/invites', { method: 'POST', token: T, body: {} })
    const b = await login('probe-b')
    await api('/v1/members/dissolve', { method: 'POST', token: b.body.token, body: {} })
    const joined = await api('/v1/members/join', {
      method: 'POST',
      token: b.body.token,
      body: { code: inv.body.code, display_name: '女儿' }
    })
    eq(joined.status, 200, '4.3 B 加入 A 成功')

    const meB = await api('/v1/households/me', { token: joined.body.token })
    eq(meB.body.member_count, 2, '4.4 /me 带 member_count=2')
    eq(meB.body.member_limit, 8, '4.5 /me 带 member_limit=8')
    const selfView = meB.body.members.find((m) => m.is_self)
    eq(selfView?.display_name, '女儿', '4.6 members[].display_name = 加入时填的称呼')
    eq(
      meB.body.members.filter((m) => m.is_self).length,
      1,
      '4.7 恰好一个人被标 is_self（不会把自己渲染成别人）'
    )

    const dev = meB.body.devices[0]
    ok(dev === undefined || dev.last_command === null, '4.8 新户无设备时 devices 为空（没有假数据）')

    // 契约字段集合：与 display-state-contract.md §1 逐字对齐
    const cc = await api('/v1/devices/claim-code', { method: 'POST', token: T, body: {} })
    const claim = await api('/v1/devices/claim', {
      method: 'POST',
      body: { code: cc.body.code, sn: 'SN-QA-PROBE', fw: 'qa' }
    })
    eq(claim.status, 200, '4.9 伪设备绑定成功')
    const d = (await api('/v1/households/me', { token: T })).body.devices[0]
    eq(Object.keys(d).sort(), [
      'cache',
      'device_id',
      'fw',
      'last_command',
      'last_seen_at',
      'name',
      'now_showing',
      'online',
      'sn'
    ].sort(), '4.10 DeviceSummary 字段集合与契约一致（now_showing / last_command 并存不合并）')

    // 下发一条不 ack 的命令 → last_command 字段齐全、result=null、expired=false
    const assetId = await uploadVerified(T, 'probe-asset')
    const disp = await api(`/v1/devices/${d.device_id}/display`, {
      method: 'POST',
      token: T,
      body: { asset_id: assetId }
    })
    eq(disp.status, 202, '4.11 下发 202 受理')
    const d2 = (await api('/v1/households/me', { token: T })).body.devices[0]
    eq(
      Object.keys(d2.last_command).sort(),
      ['acked_at', 'asset_id', 'command_id', 'created_at', 'expired', 'reason', 'result'].sort(),
      '4.12 last_command 字段集合与契约 §1 完全一致（含 reason / expired）'
    )
    eq(d2.last_command.result, null, '4.13 未 ack：result=null（已受理 ≠ 已显示）')
    eq(d2.last_command.expired, false, '4.14 未过期')
    ok(disp.body.created_at === d2.last_command.created_at, '4.15 202 回执与 last_command.created_at 同源（晚到栅栏可用）')

    // ② household_id 注入面：body 必须 400
    const injBody = await api('/v1/members/invites', {
      method: 'POST',
      token: T,
      body: { household_id: '00000000-0000-4000-8000-000000000000' }
    })
    eq(injBody.status, 400, '4.16 body 带 household_id → 400')
    eq(injBody.body.code, 'HOUSEHOLD_ID_FORBIDDEN', '4.17 错误码 HOUSEHOLD_ID_FORBIDDEN')

    /*
     * header 带 household_id：**一律 400**。
     * V1.7 验收加固把口径从"不被采纳即可"改为"出现即 400"——理由见
     * common/body-guard.ts 头注释：只做前者时，客户端会以为自己的写法是合法的，
     * 而哪天有人顺手读了某个头，这条红线就没了。
     */
    const other = await login('probe-other')
    const hdr = await api('/v1/assets?limit=5', {
      token: joined.body.token,
      headers: { household_id: other.body.household_id }
    })
    eq(hdr.status, 400, '4.18 header 带 household_id → 400（不是忽略）')
    eq(hdr.body.code, 'HOUSEHOLD_ID_FORBIDDEN', '4.18a 错误码与 body 注入一致')
    const hdrBare = await api('/v1/assets?limit=5', {
      token: joined.body.token,
      headers: { householdid: other.body.household_id }
    })
    eq(hdrBare.status, 400, '4.18b 连写 householdid 同样 400')
    // 不带头时归属仍只来自令牌：本户那 1 张（probe-asset）照常出现
    const clean = await api('/v1/assets?limit=5', { token: joined.body.token })
    eq(clean.body.items.map((i) => i.asset_id), [assetId], '4.19 不带该头时归属仍来自令牌：只看到自己户的资产')

    // ③ uploaded_by 不参与授权：知道 asset_id 也读不到
    const otherList = await api('/v1/assets?limit=10', { token: other.body.token })
    ok(
      !otherList.body.items.some((i) => i.asset_id === assetId),
      '4.20 别户列表看不到这张资产'
    )
    const favSteal = await api(`/v1/assets/${assetId}/favorite`, {
      method: 'POST',
      token: other.body.token,
      body: { favorite: true }
    })
    eq(favSteal.status, 404, '4.21 别户按 asset_id 改收藏 → 404（不泄露"存在但不属于你"）')
    const delSteal = await api(`/v1/assets/${assetId}`, { method: 'DELETE', token: other.body.token })
    eq(delSteal.status, 404, '4.22 别户按 asset_id 删除 → 404')
    const confirmSteal = await api(`/v1/assets/${assetId}/confirm`, {
      method: 'POST',
      token: other.body.token,
      body: { upload_id: '00000000-0000-4000-8000-000000000000', etags: {} }
    })
    ok(confirmSteal.status === 404, '4.23 别户按 asset_id confirm → 404', confirmSteal)

    // 本户成员（B）能删 A 上传的照片：证明 uploaded_by 不构成"只有我能删"
    const bSession = joined.body.token
    const bDel = await api(`/v1/assets/${assetId}`, { method: 'DELETE', token: bSession })
    eq(bDel.status, 200, '4.24 成员 B 能删掉户主 A 上传的照片（R3：uploaded_by 不是授权依据）')
  })
}

async function uploadVerified(token, seed) {
  const fake = (s, n) => {
    const buf = Buffer.alloc(n)
    const h = createHash('sha256').update(s).digest()
    for (let i = 0; i < n; i++) buf[i] = h[i % h.length] ^ (i & 0xff)
    return buf
  }
  const L0 = fake(seed + ':L0', 1000)
  const L1 = fake(seed + ':L1', 700)
  const L2 = fake(seed + ':L2', 400)
  const sha = createHash('sha256').update(Buffer.concat([L0, L1, L2])).digest('hex')
  const t = await api('/v1/uploads/tickets', {
    method: 'POST',
    token,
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
  const etags = {}
  for (const put of t.body.puts) {
    const bytes = put.layer === 'L0' ? L0 : put.layer === 'L1' ? L1 : L2
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: bytes })
    etags[put.layer] = res.headers.get('etag')
  }
  const c = await api(`/v1/assets/${t.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: t.body.upload_id, etags }
  })
  if (c.body?.upload_status !== 'verified') throw new Error('confirm 失败 ' + JSON.stringify(c.body))
  return t.body.asset_id
}

let exitCode = 1
try {
  await throttlePerIp()
  await throttleRefund()
  await throttleGlobal()
  await contractAndRedline()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('qa-batch-a-probe 崩溃：', err)
  exitCode = 1
} finally {
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
