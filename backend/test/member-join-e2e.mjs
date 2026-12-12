/**
 * member-join-e2e.mjs — V1.8 T12 最小成员加入（验收①~⑨）
 *
 * 只覆盖 T12 新增的三个端点：
 *   POST /v1/households/invites
 *   POST /v1/households/invites/:code/accept
 *   POST /v1/claim/resolve
 * V1.7 的 /v1/members/* 治理路由只被用来**制造非空户夹具**，不作为 T12 的验收对象。
 *
 * 与既有 e2e 一样：pglite + local storage，端口独立，DB 用 memory:// 跑完即弃。
 */
import { spawn } from 'node:child_process'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-member-join-'))
const PORT = Number(process.env.MEMBER_JOIN_E2E_PORT || 8155)
const BASE = `http://127.0.0.1:${PORT}`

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
  if (opts.key) headers['idempotency-key'] = opts.key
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
      JWT_SECRET: 'member-join-e2e-secret',
      STORAGE_SECRET: 'member-join-e2e-secret',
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
      if (r.ok) return true
    } catch {
      /* 还没起来 */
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
const invite = (token, key) =>
  api('/v1/households/invites', { method: 'POST', token, key, body: {} })
const accept = (token, code, body = {}) =>
  api(`/v1/households/invites/${code}/accept`, { method: 'POST', token, body })
const claims = (token) => JSON.parse(Buffer.from(token.split('.')[1], 'base64url').toString())

/* ---------------------------------------------------------------- 主流程 */
async function runMain() {
  console.log('\n0. 建户与夹具')
  const owner = await login('t12-owner')
  ok(owner.status < 300 && !!owner.body.token, '0.1 owner 登录')
  const TO = owner.body.token
  const hhOwner = owner.body.household_id

  const inv1 = await invite(TO, 't12-issue-1')
  eq(inv1.status, 201, '0.2 签发邀请 201')
  ok(/^[1-9]\d{5}$/.test(String(inv1.body.code)), '0.3 6 位数字码', inv1.body)
  eq(inv1.body.role, 'member', '0.4 role 恒 member')
  const code1 = inv1.body.code

  // 幂等：同 key 重放返回首次 code，不产生第二张
  const replay = await invite(TO, 't12-issue-1')
  eq(replay.body.code, code1, '0.5 同 Idempotency-Key 重放返回首次 code')

  console.log('\n1. 非 owner 签发 → 403 NOT_OWNER（验收①）')
  const guest = await login('t12-member-d')
  ok(!!guest.body.token, '1.1 member 登录（自动建空壳户）')
  const firstAccept = await accept(guest.body.token, code1)
  eq(firstAccept.status, 200, '1.2 空壳户可迁入')
  eq(firstAccept.body.joined, true, '1.3 joined=true')
  eq(firstAccept.body.household_id, hhOwner, '1.4 户号从码查，非客户端传')
  const nonOwner = await invite(firstAccept.body.tokens.token, 't12-issue-2')
  eq(nonOwner.status, 403, '1.5 非 owner 签发被拒')
  eq(nonOwner.body.code, 'NOT_OWNER', '1.6 错误码 NOT_OWNER')

  console.log('\n2. 会话重签（验收⑤）')
  const newClaims = claims(firstAccept.body.tokens.token)
  eq(newClaims.hh, hhOwner, '2.1 新 token 的 hh = 邀请码所属户')
  const oldTokenUse = await api('/v1/members', { token: guest.body.token })
  eq(oldTokenUse.status, 401, '2.2 旧 token 指向旧户，已进入新户后被 MemberGuard 拒绝')
  eq(oldTokenUse.body.code, 'MEMBER_REVOKED', '2.3 旧 token 失效原因明确')

  console.log('\n3. 同 user 重复 accept → 200 joined:false（验收⑦）')
  const again = await accept(firstAccept.body.tokens.token, code1)
  eq(again.status, 200, '3.1 重复点击不报错（先于 used 判定）')
  eq(again.body.joined, false, '3.2 joined=false 幂等')
  eq(again.body.household_id, hhOwner, '3.3 仍指向同一户')

  console.log('\n4. body 含 household_id → 400（验收④）')
  const withHh = await accept(firstAccept.body.tokens.token, code1, { household_id: hhOwner })
  eq(withHh.status, 400, '4.1 归属字段由会话/码派生，请求体出现即 400')
  eq(withHh.body.code, 'HOUSEHOLD_ID_FORBIDDEN', '4.2 错误码正确')

  console.log('\n5. 同码第二个 user 消费 → 409 INVITE_USED（验收③）')
  const inv2 = await invite(TO, 't12-issue-3')
  const second = await login('t12-member-e')
  const okSecond = await accept(second.body.token, inv2.body.code)
  eq(okSecond.status, 200, '5.1 第一个 user 消费成功')
  const third = await login('t12-member-f')
  const used = await accept(third.body.token, inv2.body.code)
  eq(used.status, 409, '5.2 第二个 user 用同码被拒')
  eq(used.body.code, 'INVITE_USED', '5.3 错误码 INVITE_USED')

  console.log('\n6. 非空旧户 → 409 HOUSEHOLD_NOT_EMPTY（验收⑥⑧）')
  const b = await login('t12-owner-b')
  const bInvite = await invite(b.body.token, 't12-b-invite')
  eq(bInvite.status, 201, '6.1 B 签发自己的 T12 邀请（造非空夹具）')
  const c = await login('t12-member-c')
  const cJoin = await accept(c.body.token, bInvite.body.code)
  eq(cJoin.status, 200, '6.2 C 加入 B 户（空壳迁入）')
  const inv3 = await invite(TO, 't12-issue-4')
  const cross = await accept(b.body.token, inv3.body.code)
  eq(cross.status, 409, '6.3 非空户跨户加入被拒')
  eq(cross.body.code, 'HOUSEHOLD_NOT_EMPTY', '6.4 错误码指明非空户，不静默丢照片')

  console.log('\n7. 跨户绝不产生跨户 members 行（验收⑧）')
  const aMembers = await api('/v1/members', { token: TO })
  const bMembers = await api('/v1/members', { token: b.body.token })
  ok(!aMembers.body.members.some((m) => m.user_id === b.body.user_id), '7.1 A 户没有 B 的 members 行')
  ok(!aMembers.body.members.some((m) => m.user_id === c.body.user_id), '7.2 A 户没有 C 的 members 行')
  eq(bMembers.body.member_count, 2, '7.3 B 户原有 2 人不变（照片/成员未丢）')

  console.log('\n8. 码仲裁 resolve（前端 bind 页分流）')
  const claim = await api('/v1/devices/claim-code', { method: 'POST', token: TO, body: {} })
  ok(!!claim.body.code, '8.1 owner 可签设备码')
  const kd = await api('/v1/claim/resolve', { method: 'POST', token: TO, body: { code: claim.body.code } })
  eq(kd.body.kind, 'device', '8.2 设备码 → device')
  const inv4 = await invite(TO, 't12-issue-5')
  const km = await api('/v1/claim/resolve', {
    method: 'POST',
    token: TO,
    body: { code: inv4.body.code }
  })
  eq(km.body.kind, 'member', '8.3 成员码 → member')
  const kn = await api('/v1/claim/resolve', {
    method: 'POST',
    token: TO,
    body: { code: '000000' }
  })
  eq(kn.body.kind, 'none', '8.4 不存在的码 → none')

  console.log('\n9. T12 不新增成员治理入口（验收⑨，路由枚举断言）')
  const src = fs.readFileSync(path.join(CWD, 'src/member/member.controller.ts'), 'utf8')
  const t12 = src.slice(src.indexOf('export class HouseholdInviteController'))
  const verbs = [...t12.matchAll(/@(Get|Post|Put|Patch|Delete)\(/g)].map((m) => m[1].toLowerCase())
  eq(
    verbs.sort(),
    ['post', 'post', 'post'],
    '9.1 T12 控制器只有 3 个 POST（签发/接受/仲裁），无列表/移除/权限入口'
  )
  ok(!/@Delete\(/.test(t12), '9.2 T12 无 DELETE 路由')
  ok(!/@Get\(/.test(t12), '9.3 T12 无 GET 成员列表路由')
}

/* ------------------------------------------------- 过期码（独立短 TTL 实例） */
async function runExpiry() {
  const P = PORT + 1
  // api() 用的是模块级 BASE，这里临时切到第二个实例
  const srv = startServer(P, { INVITE_TTL_S: '1' })
  try {
    await waitReady(P, srv)
    // 直接 fetch，避免改动全局 BASE
    const post = (p, token, body) =>
      fetch(`http://127.0.0.1:${P}` + p, {
        method: 'POST',
        headers: { 'content-type': 'application/json', authorization: 'Bearer ' + token },
        body: JSON.stringify(body)
      }).then(async (r) => ({ status: r.status, body: await r.json().catch(() => null) }))

    const owner = await post('/v1/auth/wechat/login', '', { code: 't12-expiry-owner' })
    const inv = await post('/v1/households/invites', owner.body.token, {})
    eq(inv.status, 201, '10.1 短 TTL 实例签发成功')
    const guest = await post('/v1/auth/wechat/login', '', { code: 't12-expiry-guest' })
    await new Promise((r) => setTimeout(r, 1300))
    const expired = await post(`/v1/households/invites/${inv.body.code}/accept`, guest.body.token, {})
    eq(expired.status, 410, '10.2 码过期 → 410')
    eq(expired.body.code, 'INVITE_EXPIRED', '10.3 错误码 INVITE_EXPIRED')
  } finally {
    await stopServer(srv)
  }
}

let exitCode = 1
try {
  const server = startServer(PORT)
  try {
    await waitReady(PORT, server)
    await runMain()
  } finally {
    await stopServer(server)
  }
  await runExpiry()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('member-join-e2e 崩溃：', err)
  exitCode = 1
} finally {
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
