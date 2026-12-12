/**
 * qa-revocation-sweep.mjs — QA 独立验收（最高危越权：被移除者复活）
 *
 * 既有 member-e2e 只抽查了 4 个业务接口。这里补的是"**任一**业务接口"：
 * 把会话侧全部 SessionGuard+MemberGuard 路由扫一遍，被移除者的旧 token 必须条条 401；
 * 并证明"重新登录不复活"走的是 auth.service 的 `AND m.left_at IS NULL`（不是只靠 guard）：
 *   - 登录拿到的 token 是 member_active=false / role=null；
 *   - 拿这张**新** token 打同一个接口仍然 401（说明不是"新 token 没签名"这类假阴性）；
 *   - household_id 仍是"最后一次待过的家"，说明没有偷偷新建一个户把它接走。
 *
 * 另登记一条实测行为（不是缺陷，供产品判断）：再入同一户后，移除前的旧 token 会重新有效。
 * 这是"token 绑 user+household、不绑 membership 行"的必然后果；再入需要户主发新邀请码，
 * 因此不构成越权，但产品若要求"旧会话彻底作废"需要另一条机制（token 版本号）。
 *
 * 运行：node test/qa-revocation-sweep.mjs（需先 npm run build）
 */
import { spawn } from 'node:child_process'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-obj-revoke-'))
const PORT = Number(process.env.QA_SWEEP_PORT || 8175)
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
const login = (code) => api('/v1/auth/wechat/login', { method: 'POST', body: { code } })

const server = spawn(process.execPath, ['dist/main.js'], {
  cwd: CWD,
  env: {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: 'memory://',
    STORAGE_DRIVER: 'local',
    STORAGE_DIR,
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'qa-sweep-secret',
    STORAGE_SECRET: 'qa-sweep-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    OTA_ADMIN_TOKEN: '',
    NODE_ENV: 'test'
  },
  stdio: ['ignore', 'pipe', 'pipe']
})
let log = ''
server.stdout.on('data', (d) => (log += d.toString()))
server.stderr.on('data', (d) => (log += d.toString()))

/** 会话侧全部「需要活跃成员行」的路由（与 @UseGuards(SessionGuard, MemberGuard) 一一对应） */
const UUID = '00000000-0000-4000-8000-000000000000'
const SESSION_ROUTES = [
  ['GET', '/v1/households/me'],
  ['GET', '/v1/members'],
  ['POST', '/v1/members/invites'],
  ['POST', '/v1/members/leave'],
  ['POST', '/v1/members/owner'],
  ['POST', '/v1/members/dissolve'],
  ['DELETE', `/v1/members/${UUID}`],
  ['GET', '/v1/assets?limit=5'],
  ['POST', `/v1/assets/${UUID}/favorite`],
  ['POST', `/v1/assets/${UUID}/reindex`],
  ['POST', `/v1/assets/${UUID}/confirm`],
  ['DELETE', `/v1/assets/${UUID}`],
  ['GET', `/v1/assets/${UUID}/label-job`],
  ['POST', `/v1/assets/${UUID}/label-job/retry`],
  ['GET', '/v1/assets/duplicate-candidates'],
  ['GET', '/v1/albums/templates'],
  ['GET', '/v1/albums/recent/items'],
  ['POST', '/v1/albums/recent/config'],
  ['POST', '/v1/uploads/tickets'],
  ['POST', '/v1/geo/reverse'],
  ['DELETE', '/v1/geo/places'],
  ['POST', '/v1/dialog/query'],
  ['GET', `/v1/dialog/${UUID}`],
  ['POST', '/v1/devices/claim-code'],
  ['POST', `/v1/devices/${UUID}/display`]
]

async function run() {
  for (let i = 0; i < 80; i++) {
    try {
      if ((await fetch(BASE + '/healthz')).ok) break
    } catch {
      /* not up */
    }
    if (i === 79) throw new Error('服务未就绪：\n' + log)
    await new Promise((r) => setTimeout(r, 250))
  }

  console.log('\n0. 户主 + 成员')
  const owner = await login('revoke-owner')
  const inv = await api('/v1/members/invites', { method: 'POST', token: owner.body.token, body: {} })
  const guest = await login('revoke-guest')
  await api('/v1/members/dissolve', { method: 'POST', token: guest.body.token, body: {} })
  const joined = await api('/v1/members/join', {
    method: 'POST',
    token: guest.body.token,
    body: { code: inv.body.code, display_name: '老二' }
  })
  eq(joined.status, 200, '0.1 成员加入成功')
  const guestId = joined.body.user_id
  const oldToken = joined.body.token
  const oldRefresh = joined.body.refresh_token
  eq((await api('/v1/households/me', { token: oldToken })).status, 200, '0.2 移除前旧 token 可用（200）')
  const guestHh = joined.body.household_id

  console.log('\n1. 户主移除 → 旧 token 扫全部业务路由')
  eq((await api(`/v1/members/${guestId}`, { method: 'DELETE', token: owner.body.token })).status, 200, '1.1 移除成功')
  let notRevoked = []
  for (const [m, p] of SESSION_ROUTES) {
    const r = await api(p, { method: m, token: oldToken, body: m === 'GET' || m === 'DELETE' ? undefined : {} })
    if (!(r.status === 401 && r.body?.code === 'MEMBER_REVOKED')) {
      notRevoked.push(`${m} ${p} → ${r.status} ${r.body?.code}`)
    }
  }
  eq(notRevoked, [], `1.2 全部 ${SESSION_ROUTES.length} 条会话路由都是 401 MEMBER_REVOKED`)
  if (notRevoked.length) console.log('     漏网：\n       ' + notRevoked.join('\n       '))

  eq(
    (await api('/v1/auth/refresh', { method: 'POST', body: { refresh_token: oldRefresh } })).status,
    401,
    '1.3 旧 refresh_token 也换不出会话（refresh 同样查 left_at）'
  )

  console.log('\n2. 重新登录不复活（R-3 的唯一真实执行点 = auth.service 的 left_at IS NULL）')
  const re = await login('revoke-guest')
  ok(re.status < 300, '2.1 重新登录不 500（不会撞 users.openid 唯一键）', re)
  eq(re.body.member_active, false, '2.2 member_active=false（说明登录查询没命中活跃行）')
  eq(re.body.role, null, '2.3 role=null（没有身份可言）')
  eq(re.body.household_id, guestHh, '2.4 household_id 仍是最后一次待过的家（没有偷偷新建一个户接走他）')
  // 用新 token 再扫一遍：避免"新 token 没签名"这类假阴性
  const reMe = await api('/v1/households/me', { token: re.body.token })
  eq({ status: reMe.status, code: reMe.body.code }, { status: 401, code: 'MEMBER_REVOKED' }, '2.5 新 token 打业务接口仍是 401 MEMBER_REVOKED')
  const re2 = await login('revoke-guest')
  eq(re2.body.household_id, guestHh, '2.6 再登录一次 house家 id 稳定（没有每次登录新建一个户）')

  console.log('\n3. 再入同户是合法路径（移除 ≠ 拉黑），并登记旧 token 的实测行为')
  const inv2 = await api('/v1/members/invites', { method: 'POST', token: owner.body.token, body: {} })
  const rejoin = await api('/v1/members/join', {
    method: 'POST',
    token: re.body.token,
    body: { code: inv2.body.code, display_name: '老二' }
  })
  eq(rejoin.status, 200, '3.1 户主发新码后可再入（不是永久拉黑）')
  eq(rejoin.body.already_member, false, '3.2 标记为重新加入')
  eq(rejoin.body.member_count, 2, '3.3 人数回到 2（复用同一行，没有重复建行）')
  const afterRejoin = await api('/v1/households/me', { token: rejoin.body.token })
  eq(afterRejoin.status, 200, '3.4 新会话可用')
  const oldAfterRejoin = await api('/v1/households/me', { token: oldToken })
  console.log(
    `     [登记行为] 再入同户后，移除前的旧 token → ${oldAfterRejoin.status} ${oldAfterRejoin.body?.code || 'OK'}` +
      '（token 绑 user+household 不绑 membership 行；再入需户主发码，故非越权）'
  )
}

let exitCode = 1
try {
  await run()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('qa-revocation-sweep 崩溃：', err)
  exitCode = 1
} finally {
  await new Promise((resolve) => {
    if (server.exitCode !== null) return resolve()
    server.once('exit', resolve)
    server.kill('SIGTERM')
    setTimeout(resolve, 5000)
  })
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
