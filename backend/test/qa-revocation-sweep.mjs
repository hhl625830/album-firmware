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
 * §4 是 V1.8 多活跃户语义的补充：一个人同时在两个户里，被 A 户移除后
 * **只**让 A 户的 token 失效，B 户的 token 与成员关系必须原样 —— 且 B 的 token
 * 仍然进不去 A 户（多身份不等于跨户通行证）。
 *
 * 运行：node test/qa-revocation-sweep.mjs（需先 npm run build）
 */
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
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
const claims = (token) => JSON.parse(Buffer.from(token.split('.')[1], 'base64url').toString())
const sha256 = (s) => createHash('sha256').update(s).digest('hex')
const ticketBody = (seed) => ({
  bytes: 1024,
  content_sha256: sha256(seed),
  layers: [
    { layer: 'L0', width: 640, height: 480 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
})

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

  /* ---------------------------------------------------------------------
   * 4. 多身份吊销隔离：G 同时在 X、Y 两户，被 X 移除后 Y 必须完好无损，
   *    且 Y 的 token 仍然进不去 X（多身份 ≠ 跨户通行证）。
   * ------------------------------------------------------------------- */
  console.log('\n4. 多身份吊销隔离（G 同时在 X/Y 户，被 X 移除只失效 X）')
  const ownerX = await login('revoke-owner-x')
  const ownerY = await login('revoke-owner-y')
  const guestG = await login('revoke-guest-g')
  ok(!!ownerX.body.token && !!ownerY.body.token && !!guestG.body.token, '4.0 三个账号登录成功')
  const hhX = ownerX.body.household_id
  const hhY = ownerY.body.household_id
  const hhOwn = guestG.body.household_id
  ok(new Set([hhX, hhY, hhOwn]).size === 3, '4.0b 三户互不相同', { hhX, hhY, hhOwn })

  const invX = await api('/v1/members/invites', { method: 'POST', token: ownerX.body.token, body: {} })
  const joinX = await api('/v1/members/join', {
    method: 'POST',
    token: guestG.body.token,
    body: { code: invX.body.code, display_name: 'G' }
  })
  eq(joinX.status, 200, '4.1 G 加入 X 户 200')
  const TOKEN_GX = joinX.body.token
  const userG = joinX.body.user_id
  eq(claims(TOKEN_GX).hh, hhX, '4.2 TOKEN_GX 的 hh claim = X 户')

  const invY = await api('/v1/members/invites', { method: 'POST', token: ownerY.body.token, body: {} })
  const joinY = await api('/v1/members/join', {
    method: 'POST',
    token: TOKEN_GX, // 用"属于 X 的 token"再加入 Y：join 只挂 SessionGuard，身份取 sub
    body: { code: invY.body.code, display_name: 'G' }
  })
  eq(joinY.status, 200, '4.3 G 再用 X 户 token 加入 Y 户 200（多身份新增）')
  const TOKEN_GY = joinY.body.token
  eq(joinY.body.household_id, hhY, '4.4 join 响应 household_id = Y 户')
  eq(claims(TOKEN_GY).hh, hhY, '4.5 TOKEN_GY 的 hh claim = Y 户')

  const yMembersBefore = await api('/v1/members', { token: ownerY.body.token })
  const yAssetsBefore = await api('/v1/assets?limit=50', { token: ownerY.body.token })
  eq(yMembersBefore.body.member_count, 2, '4.6 夹具：Y 户移除前 2 人（ownerY + G）')
  ok(
    yMembersBefore.body.members.some((m) => m.user_id === userG && m.role === 'member'),
    '4.7 夹具：G 在 Y 户是 member'
  )
  const gMineBefore = await api('/v1/households/mine', { token: TOKEN_GY })
  eq(gMineBefore.body.households.length, 3, '4.8 夹具：G 此时有 3 个活跃户（自有 + X + Y）')

  // X 户专属资产与设备：稍后证明 G 的 Y token 碰不到它们
  const assetXRes = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: ownerX.body.token,
    body: ticketBody('revoke-x-asset-1')
  })
  eq(assetXRes.status, 201, '4.9 X 户建专属资产（上传票）201')
  const assetX = assetXRes.body.asset_id
  ok(!!assetX, '4.10 拿到 X 户资产 id', assetXRes.body)
  const claimCodeX = await api('/v1/devices/claim-code', {
    method: 'POST',
    token: ownerX.body.token,
    body: {}
  })
  const deviceXRes = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: claimCodeX.body.code, sn: 'QA-SWEEP-X-SN', name: 'X相框' }
  })
  eq(deviceXRes.status, 200, '4.11 X 户绑定专属设备 200')
  const deviceX = deviceXRes.body.device_id
  ok(!!deviceX, '4.12 拿到 X 户设备 id', deviceXRes.body)

  // 移除 G from X
  const removedG = await api(`/v1/members/${userG}`, { method: 'DELETE', token: ownerX.body.token })
  eq(removedG.status, 200, '4.13 ownerX 移除 G 200')

  // 4A. TOKEN_GX 对 X 户的全部会话路由 → 401 MEMBER_REVOKED
  const X_ROUTES = [
    ['GET', '/v1/households/me', undefined],
    ['GET', '/v1/members', undefined],
    ['GET', '/v1/assets?limit=5', undefined],
    ['POST', '/v1/uploads/tickets', ticketBody('revoke-x-after-removal')]
  ]
  const notRevokedX = []
  for (const [m, p, body] of X_ROUTES) {
    const r = await api(p, { method: m, token: TOKEN_GX, body })
    if (!(r.status === 401 && r.body?.code === 'MEMBER_REVOKED')) {
      notRevokedX.push(`${m} ${p} → ${r.status} ${r.body?.code}`)
    }
  }
  eq(notRevokedX, [], '4.14 TOKEN_GX 对 X 户四条会话路由全部 401 MEMBER_REVOKED')
  if (notRevokedX.length) console.log('     漏网：\n       ' + notRevokedX.join('\n       '))

  // 4B. TOKEN_GY 对 Y 户完好（未被殃及）
  const gyMe = await api('/v1/households/me', { token: TOKEN_GY })
  eq(gyMe.status, 200, '4.15 TOKEN_GY 对 Y 户 households/me → 200（未被殃及）')
  // /v1/households/me 响应没有 household_id 字段，等价的户界证明 = hh claim + 成员列表内容
  eq(claims(TOKEN_GY).hh, hhY, '4.16 TOKEN_GY 仍指向 Y 户（hh claim 未被改）')
  const gyMembers = await api('/v1/members', { token: TOKEN_GY })
  eq(gyMembers.status, 200, '4.17 TOKEN_GY 读 Y 户成员 200')
  ok(
    gyMembers.body.members.some((m) => m.user_id === userG),
    '4.18 Y 户成员列表仍含 G'
  )
  ok(
    gyMembers.body.members.some((m) => m.role === 'owner'),
    '4.19 Y 户 owner 仍在'
  )
  eq(gyMembers.body.member_count, yMembersBefore.body.member_count, '4.20 Y 户 member_count 不变（旧户零改动）')
  const yMembersAfter = await api('/v1/members', { token: ownerY.body.token })
  eq(yMembersAfter.body.members, yMembersBefore.body.members, '4.21 Y 户成员列表逐字段不变')
  const yAssetsAfter = await api('/v1/assets?limit=50', { token: ownerY.body.token })
  eq(yAssetsAfter.body.items, yAssetsBefore.body.items, '4.22 Y 户资产列表逐字段不变')

  // 4C. TOKEN_GY 仍然进不去 X 户（多身份 ≠ 跨户通行证）
  const gyFavX = await api(`/v1/assets/${assetX}/favorite`, {
    method: 'POST',
    token: TOKEN_GY,
    body: { favorite: true }
  })
  eq({ s: gyFavX.status, c: gyFavX.body?.code }, { s: 404, c: 'ASSET_NOT_FOUND' }, '4.23 GY 改 X 户资产收藏 → 404 ASSET_NOT_FOUND')
  const gyDelX = await api(`/v1/assets/${assetX}`, { method: 'DELETE', token: TOKEN_GY })
  eq({ s: gyDelX.status, c: gyDelX.body?.code }, { s: 404, c: 'ASSET_NOT_FOUND' }, '4.24 GY 删 X 户资产 → 404')
  const gyDisplayX = await api(`/v1/devices/${deviceX}/display`, {
    method: 'POST',
    token: TOKEN_GY,
    body: { asset_id: assetX }
  })
  eq({ s: gyDisplayX.status, c: gyDisplayX.body?.code }, { s: 404, c: 'DEVICE_NOT_FOUND' }, '4.25 GY 让 X 户相框显示 → 404 DEVICE_NOT_FOUND')
  const gyRenameX = await api(`/v1/devices/${deviceX}`, {
    method: 'PUT',
    token: TOKEN_GY,
    body: { name: '被 GY 改名' }
  })
  eq({ s: gyRenameX.status, c: gyRenameX.body?.code }, { s: 404, c: 'DEVICE_NOT_FOUND' }, '4.26 GY 改 X 户设备名 → 404')
  const gyAssets = await api('/v1/assets?limit=50', { token: TOKEN_GY })
  ok(
    !(gyAssets.body.items || []).some((a) => a.id === assetX),
    '4.27 GY 的资产列表里没有 X 户资产（0 串户）'
  )

  // 4D. 被移除户的 refresh 也换不出会话；剩余身份不受影响
  const gyRefreshX = await api('/v1/auth/refresh', {
    method: 'POST',
    body: { refresh_token: joinX.body.refresh_token }
  })
  eq(
    { s: gyRefreshX.status, c: gyRefreshX.body?.code },
    { s: 401, c: 'MEMBER_REVOKED' },
    '4.28 用 X 户 refresh 刷新 → 401 MEMBER_REVOKED（refresh 同样查 left_at）'
  )
  const gyRefreshY = await api('/v1/auth/refresh', {
    method: 'POST',
    body: { refresh_token: joinY.body.refresh_token }
  })
  eq(gyRefreshY.status < 300, true, '4.29 用 Y 户 refresh 刷新 → 2xx（另一身份的会话存活）', gyRefreshY)
  eq(claims(gyRefreshY.body.token).hh, hhY, '4.30 刷新后 hh 仍是 Y 户（refresh 按 claims.hh 恢复）')
  const gMineAfter = await api('/v1/households/mine', { token: TOKEN_GY })
  const mineAfterIds = (gMineAfter.body.households || []).map((h) => h.household_id).sort()
  eq(mineAfterIds, [hhOwn, hhY].sort(), '4.31 G 的活跃户从 3 变 2：X 消失、Y 与自有户保留')
  const xMembersAfter = await api('/v1/members', { token: ownerX.body.token })
  ok(!xMembersAfter.body.members.some((m) => m.user_id === userG), '4.32 X 户成员列表已无 G')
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
