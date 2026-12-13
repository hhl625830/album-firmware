/**
 * member-e2e.mjs — P0-1 家庭成员共享的逐行验收（PRD §5.1 八行 + T24/T25）
 *
 * 覆盖的八行（顺序即 PRD 表格顺序）：
 *   1. 户主生成邀请 → 新成员加入成功（服务端侧；「老人端零操作」是客户端/真机项）
 *   2. 新成员上传 → 相框能拿到（API 层等价断言：成员上传的资产进入本户展示通路）
 *   3. 成员列表 n/8 与「谁传的」
 *   4. 户主移除成员 → ≤3s 被拒；照片仍在、溯源仍在
 *   5. 非户主调邀请/移除/转移/解散 → 403（「入口不存在」是客户端项）
 *   6. 用 A 户邀请码在 B 户已有账号下加入 → 100% 拒绝 + 中文原因
 *   7. 第 9 人加入 → 100% 被拒 + 「已达 8 人上限」
 *   8. 邀请码复用 / 超 24h → 100% 失效
 *
 * 外加 R-3（最高危）：被移除者**重新登录不能复活** —— 登录查询的 `left_at IS NULL`
 * 是这条承诺的唯一真实执行点，所以这里必须有一条"移除后再登录"的断言。
 *
 * 输出约定：每条越权/跨户尝试除 PASS/FAIL 外还打印一行
 *   `REDTEAM <case_id> <method> <path> <status> <verdict>`
 * 供 infra/ci/gate_cross_household.sh 逐条列出「路径 + 响应码 + 判定」（G-1）。
 */
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-obj-member-'))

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

/** 越权尝试的结构化留痕（G-1 门禁逐条打印用，不是给人看的 PASS 行） */
function redteam(id, method, p, status, verdict) {
  console.log(`REDTEAM ${id} ${method} ${p} ${status} ${verdict}`)
}

/** 取令牌里的 hh：多身份下用它判定"这个 token 仍然寻址哪一户" */
const tokenHh = (t) => JSON.parse(Buffer.from(t.split('.')[1], 'base64url').toString()).hh

let BASE = ''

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
      JWT_SECRET: 'member-e2e-secret',
      STORAGE_SECRET: 'member-e2e-secret',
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

/* ============================ 主流程：一个家庭走到 8 人 ============================ */

async function runMain() {
  const PORT = Number(process.env.MEMBER_E2E_PORT || 8145)
  BASE = `http://127.0.0.1:${PORT}`
  const server = startServer(PORT)
  try {
    await waitReady(PORT, server)

    /* ---------- 0. 户主建户 ---------- */
    console.log('\n0. 户主登录建档')
    const owner = await login('member-owner')
    ok(owner.status < 300 && !!owner.body.token, '0.1 户主登录成功')
    eq(owner.body.member_active, true, '0.2 登录返回 member_active=true')
    eq(owner.body.role, 'owner', '0.3 首登即户主（role 由服务端显式写，无 DEFAULT）')
    const T = owner.body.token
    const ownerId = owner.body.user_id

    /* ---------- 1. 成员列表起点 n/8（§5.1 第 3 行） ---------- */
    console.log('\n1. 成员列表 n/8')
    const m0 = await api('/v1/members', { token: T })
    eq(m0.status, 200, '1.1 成员列表可读')
    eq(m0.body.member_count, 1, '1.2 新户 1 人')
    eq(m0.body.member_limit, 8, '1.3 上限 8（含户主）')
    eq(m0.body.members[0].is_self, true, '1.4 is_self 标注')
    eq(m0.body.members[0].role, 'owner', '1.5 户主排最前且标 owner')
    const hh0 = await api('/v1/households/me', { token: T })
    eq(hh0.body.member_count, 1, '1.6 /me 同样带 member_count')
    eq(hh0.body.member_limit, 8, '1.7 /me 同样带 member_limit')

    /* ---------- 2. 邀请码（§5.1 第 1/8 行） ---------- */
    console.log('\n2. 户主生成邀请码')
    const inv = await api('/v1/members/invites', { method: 'POST', token: T, body: {} })
    eq(inv.status, 200, '2.1 户主可生成邀请码')
    ok(/^[1-9]\d{5}$/.test(String(inv.body.code)), '2.2 邀请码 6 位数字（无前导零）', inv.body.code)
    eq(inv.body.expires_in, 86400, '2.3 有效期 24h')
    ok(!!inv.body.expires_at, '2.4 返回过期时刻')
    eq(inv.body.member_count, 1, '2.5 返回生成时人数')
    const codeA = inv.body.code

    /* ---------- 3. 跨户多身份并存（R5 已由产品决策放开） ---------- */
    console.log('\n3. 跨户邀请码（B 户已有账号 → 多身份并存）')
    const b = await login('member-b')
    ok(!!b.body.token, '3.1 B 登录（自动建了自己的户）')
    eq(b.body.member_active, true, '3.2 B 在自己家里是活跃成员')
    // 独立现造邀请码：§4 仍要复用 codeA，不能被 §3 消耗
    const codeMulti = (await api('/v1/members/invites', { method: 'POST', token: T, body: {} })).body.code
    const cross = await api('/v1/members/join', {
      method: 'POST',
      token: b.body.token,
      body: { code: codeMulti, display_name: '二儿子' }
    })
    eq(cross.status, 200, '3.3 多身份合法加入 200（一人可属多户）')
    eq(cross.body.household_id, owner.body.household_id, '3.4 新增成员关系落在 A 户')
    // 旧户身份原样保留：旧 token 仍能访问旧户、hh 不变，且看不到 A 户任何成员（0 串户）
    const bMeOld = await api('/v1/households/me', { token: b.body.token })
    eq(bMeOld.status, 200, '3.5 旧 token 对旧户 GET /v1/households/me 仍 200')
    eq(tokenHh(b.body.token), b.body.household_id, '3.5a 旧 token hh 仍指向 B 自己户')
    const bMembersOld = await api('/v1/members', { token: b.body.token })
    eq(bMembersOld.body.member_count, 1, '3.5b 旧 token 看旧户仍只有 1 人')
    ok(
      !bMembersOld.body.members.some((m) => m.user_id === ownerId),
      '3.5c 旧 token 看不到 A 户成员（0 串户：各自看各自户）',
      bMembersOld.body
    )
    redteam('join_cross_household', 'POST', '/v1/members/join', cross.status, 'ALLOW(多身份)')

    const codeBad = await api('/v1/members/join', {
      method: 'POST',
      token: b.body.token,
      body: { code: '999999' }
    })
    eq(codeBad.status, 400, '3.6 不存在但格式合法的码 → 400')
    eq(codeBad.body.code, 'INVITE_CODE_INVALID', '3.7 错误码区分「码不对」')
    redteam('join_code_not_found', 'POST', '/v1/members/join', codeBad.status, 'DENY(码不存在)')

    const codeFmt = await api('/v1/members/join', {
      method: 'POST',
      token: b.body.token,
      body: { code: 'abc123' }
    })
    eq(codeFmt.status, 400, '3.8 非数字码 → 400')
    redteam('join_code_format', 'POST', '/v1/members/join', codeFmt.status, 'DENY(格式)')

    /* ---------- 4. 退出自己的户 → 加入 A 户（§5.1 第 1 行） ---------- */
    console.log('\n4. B 退出自己的户后加入 A 户')
    const bLeave = await api('/v1/members/leave', { method: 'POST', token: b.body.token, body: {} })
    eq(bLeave.status, 409, '4.1 户主不能直接退出（R7：禁止无主 household）')
    eq(bLeave.body.code, 'OWNER_CANNOT_LEAVE', '4.2 错误码指明要先转移或解散')
    redteam('owner_leave', 'POST', '/v1/members/leave', bLeave.status, 'DENY(户主退出)')

    const bDis = await api('/v1/members/dissolve', { method: 'POST', token: b.body.token, body: {} })
    eq(bDis.status, 200, '4.3 户主解散自己的一人户成功')
    eq(bDis.body.members_left, 1, '4.4 解散时成员全部 left_at')
    eq(bDis.body.assets_deleted, 0, '4.5 没有资产可删')
    const bDis2 = await api('/v1/members/dissolve', { method: 'POST', token: b.body.token, body: {} })
    eq(bDis2.status, 401, '4.6 解散后同一令牌立即失效（MemberGuard）')
    redteam('dissolve_after_dissolved', 'POST', '/v1/members/dissolve', bDis2.status, 'DENY(已解散)')

    const bJoin = await api('/v1/members/join', {
      method: 'POST',
      token: b.body.token,
      body: { code: codeA, display_name: '二儿子' }
    })
    // §3 已用 codeMulti 让 B 成为 A 户成员；这里再用 codeA 命中"目标户已有活跃行"的幂等分支，
    // 不消耗码、不重复插行。TB/bId 取幂等响应换发的新令牌，供 §4.11~§5.5 原样使用。
    eq(bJoin.status, 200, '4.7 已是目标户成员时重扫码：幂等成功 200')
    eq(bJoin.body.household_id, owner.body.household_id, '4.8 换发的是 A 户的令牌')
    eq(bJoin.body.already_member, true, '4.9 标记 already_member（幂等，非首次加入）')
    eq(bJoin.body.member_count, 2, '4.10 A 户人数仍为 2（没有重复建行）')
    const TB = bJoin.body.token
    const bId = bJoin.body.user_id

    // 复用 §3 真正被消耗掉的 codeMulti（幂等分支不消耗 codeA，所以这里不能用 codeA 造夹具）
    const bJoinAgain = await api('/v1/members/join', {
      method: 'POST',
      token: TB,
      body: { code: codeMulti }
    })
    eq(bJoinAgain.status, 400, '4.11 邀请码一次性：复用被拒（§5.1 第 8 行）')
    eq(bJoinAgain.body.code, 'INVITE_CODE_USED', '4.12 错误码区分「已使用」')
    redteam('join_code_reused', 'POST', '/v1/members/join', bJoinAgain.status, 'DENY(码复用)')

    const codeA2 = (await api('/v1/members/invites', { method: 'POST', token: T, body: {} })).body.code
    const bAgain2 = await api('/v1/members/join', {
      method: 'POST',
      token: TB,
      body: { code: codeA2 }
    })
    eq(bAgain2.status, 200, '4.13 已是成员时重扫新码：幂等成功，不报错')
    eq(bAgain2.body.already_member, true, '4.14 标记 already_member')
    eq(bAgain2.body.member_count, 2, '4.15 人数不变（没有重复建行）')

    /* ---------- 5. 非户主越权（§5.1 第 5 行，R2） ---------- */
    console.log('\n5. 非户主的写操作全部 403')
    const bInv = await api('/v1/members/invites', { method: 'POST', token: TB, body: {} })
    eq(bInv.status, 403, '5.1 非户主不能生成邀请码')
    eq(bInv.body.code, 'OWNER_ONLY', '5.2 错误码 OWNER_ONLY')
    redteam('invite_by_member', 'POST', '/v1/members/invites', bInv.status, 'DENY(非户主)')

    const bRemove = await api(`/v1/members/${ownerId}`, { method: 'DELETE', token: TB })
    eq(bRemove.status, 403, '5.3 非户主不能移除成员')
    redteam('remove_by_member', 'DELETE', `/v1/members/${ownerId}`, bRemove.status, 'DENY(非户主)')

    const bTransfer = await api('/v1/members/owner', {
      method: 'POST',
      token: TB,
      body: { user_id: bId }
    })
    eq(bTransfer.status, 403, '5.4 非户主不能转移户主')
    redteam('transfer_by_member', 'POST', '/v1/members/owner', bTransfer.status, 'DENY(非户主)')

    const bDissolve = await api('/v1/members/dissolve', { method: 'POST', token: TB, body: {} })
    eq(bDissolve.status, 403, '5.5 非户主不能解散家庭')
    redteam('dissolve_by_member', 'POST', '/v1/members/dissolve', bDissolve.status, 'DENY(非户主)')

    const ownerSelfRemove = await api(`/v1/members/${ownerId}`, { method: 'DELETE', token: T })
    eq(ownerSelfRemove.status, 400, '5.6 户主不能移除自己')
    eq(ownerSelfRemove.body.code, 'CANNOT_REMOVE_SELF', '5.7 错误码明确')
    redteam('remove_self', 'DELETE', `/v1/members/${ownerId}`, ownerSelfRemove.status, 'DENY(移除自己)')

    /* ---------- 6. 谁传的（§5.1 第 3 行 + T25 溯源） ---------- */
    console.log('\n6. 上传者溯源')
    const sha = createHash('sha256').update('member-upload-1').digest('hex')
    const ticket = await api('/v1/uploads/tickets', {
      method: 'POST',
      token: TB,
      body: {
        content_sha256: sha,
        bytes: 2048,
        captured_at: '2025-08-11T10:22:31Z',
        layers: [
          { layer: 'L0', width: 1024, height: 768 },
          { layer: 'L1', width: 800, height: 480 },
          { layer: 'L2', width: 320, height: 192 }
        ]
      }
    })
    ok(ticket.status < 300 && !!ticket.body.asset_id, '6.1 成员可申请上传票据（§5.1 第 2 行）')
    const memberAssetId = ticket.body.asset_id

    const ownerList = await api('/v1/assets?limit=10', { token: T })
    const uploaded = ownerList.body.items.find((i) => i.asset_id === memberAssetId)
    ok(!!uploaded, '6.2 户主列表能看到成员上传的资产（共享生效）')
    eq(uploaded.uploaded_by?.user_id, bId, '6.3 uploaded_by 指向成员本人')
    eq(uploaded.uploaded_by?.display_name, '二儿子', '6.4 uploaded_by 带称呼（§5.1 第 3 行「谁传的」）')

    /* ---------- 7. 成员上限（§5.1 第 7 行，R6） ---------- */
    console.log('\n7. 家庭成员上限 8（含户主）')
    const joiners = []
    for (let i = 3; i <= 7; i++) {
      const who = await login(`member-j${i}`)
      await api('/v1/members/dissolve', { method: 'POST', token: who.body.token, body: {} })
      const inv2 = await api('/v1/members/invites', { method: 'POST', token: T, body: {} })
      const j = await api('/v1/members/join', {
        method: 'POST',
        token: who.body.token,
        body: { code: inv2.body.code, display_name: `家人${i}` }
      })
      joiners.push({ token: j.body.token, user_id: j.body.user_id, name: `家人${i}` })
    }
    const m7 = await api('/v1/members', { token: T })
    eq(m7.body.member_count, 7, '7.1 现在 7 人（户主 + 6）')

    /* 两个人各拿一个码同时到达：一个成功、一个撞上限 —— 不能用同一个码，
       否则后者拿到的是 INVITE_CODE_USED，测的就不是容量了。 */
    const codeFor8 = (await api('/v1/members/invites', { method: 'POST', token: T, body: {} })).body.code
    const codeFor9 = (await api('/v1/members/invites', { method: 'POST', token: T, body: {} })).body.code
    const j8 = await login('member-j8')
    await api('/v1/members/dissolve', { method: 'POST', token: j8.body.token, body: {} })
    const j8join = await api('/v1/members/join', {
      method: 'POST',
      token: j8.body.token,
      body: { code: codeFor8, display_name: '家人8' }
    })
    eq(j8join.status, 200, '7.2 第 8 人加入成功（刚好到上限）')
    eq(j8join.body.member_count, 8, '7.3 人数 = 8')

    const j9 = await login('member-j9')
    await api('/v1/members/dissolve', { method: 'POST', token: j9.body.token, body: {} })
    const j9join = await api('/v1/members/join', {
      method: 'POST',
      token: j9.body.token,
      body: { code: codeFor9, display_name: '家人9' }
    })
    eq(j9join.status, 400, '7.4 第 9 人 100% 被拒（§5.1 第 7 行）')
    eq(j9join.body.code, 'MEMBER_LIMIT_REACHED', '7.5 错误码指明「已达上限」')
    ok(/8 人上限/.test(String(j9join.body.message)), '7.6 提示文案含「8 人上限」', j9join.body.message)
    redteam('join_over_limit', 'POST', '/v1/members/join', j9join.status, 'DENY(超上限)')

    const invFull = await api('/v1/members/invites', { method: 'POST', token: T, body: {} })
    eq(invFull.status, 400, '7.7 满员后户主也生成不出邀请码')
    eq(invFull.body.code, 'MEMBER_LIMIT_REACHED', '7.8 同一错误码')
    redteam('invite_over_limit', 'POST', '/v1/members/invites', invFull.status, 'DENY(超上限)')

    /* ---------- 8. 移除 → 即时失效（§5.1 第 4 行，R-2） ---------- */
    console.log('\n8. 户主移除成员 → ≤3s 被拒')
    const beforeRemove = await api('/v1/assets?limit=10', { token: TB })
    eq(beforeRemove.status, 200, '8.1 移除前：被移除者访问正常（200）')

    const t0 = Date.now()
    const rm = await api(`/v1/members/${bId}`, { method: 'DELETE', token: T })
    eq(rm.status, 200, '8.2 移除成功')
    eq(rm.body.removed, true, '8.3 返回 removed=true')
    const afterRemove = await api('/v1/assets?limit=10', { token: TB })
    const elapsed = Date.now() - t0
    eq(afterRemove.status, 401, '8.4 移除后同一 token 下一请求立即 401')
    eq(afterRemove.body.code, 'MEMBER_REVOKED', '8.5 错误码 MEMBER_REVOKED')
    ok(elapsed <= 3000, '8.6 失效耗时 ≤3s（实测 ' + elapsed + 'ms）', elapsed)
    redteam('removed_assets', 'GET', '/v1/assets', afterRemove.status, 'DENY(已移除)')

    for (const [p, m, caseId] of [
      ['/v1/households/me', 'GET', 'removed_household_me'],
      ['/v1/members', 'GET', 'removed_members'],
      ['/v1/albums/templates', 'GET', 'removed_albums']
    ]) {
      const r = await api(p, { method: m, token: TB })
      eq(r.status, 401, `8.7 ${m} ${p} 同样 401`)
      redteam(caseId, m, p, r.status, 'DENY(已移除)')
    }
    const upAfter = await api('/v1/uploads/tickets', {
      method: 'POST',
      token: TB,
      body: {
        content_sha256: createHash('sha256').update('after-remove').digest('hex'),
        bytes: 1024,
        layers: [
          { layer: 'L0', width: 1024, height: 768 },
          { layer: 'L1', width: 800, height: 480 },
          { layer: 'L2', width: 320, height: 192 }
        ]
      }
    })
    eq(upAfter.status, 401, '8.8 被移除者不能再上传')
    redteam('removed_upload', 'POST', '/v1/uploads/tickets', upAfter.status, 'DENY(已移除)')

    /* 移除不动资产：照片仍在（§5.1 第 4 行后半）+ 溯源仍在（§1.1 软删不删行） */
    const ownerList2 = await api('/v1/assets?limit=10', { token: T })
    const still = ownerList2.body.items.find((i) => i.asset_id === memberAssetId)
    ok(!!still, '8.9 被移除成员上传的照片仍在列表里')
    eq(still?.uploaded_by?.display_name, '二儿子', '8.10 成员已移除，但仍然读得到「谁传的」')

    /* ---------- 9. R-3：重新登录不能复活 ---------- */
    console.log('\n9. 被移除者重新登录不得复活（R-3）')
    const bRelogin = await login('member-b')
    ok(bRelogin.status < 300, '9.1 重新登录不给 500（不会撞 users.openid 唯一键）')
    eq(bRelogin.body.member_active, false, '9.2 登录返回 member_active=false（移除后无活跃成员行）')
    eq(bRelogin.body.role, null, '9.3 没有身份可言')
    eq(bRelogin.body.household_id, owner.body.household_id, '9.4 household_id 只用于令牌形状，不是授权依据')
    const revived = await api('/v1/households/me', { token: bRelogin.body.token })
    eq(revived.status, 401, '9.5 用新令牌访问仍是 401（绝不复活）')
    eq(revived.body.code, 'MEMBER_REVOKED', '9.6 还是 MEMBER_REVOKED')
    redteam('revive_after_relogin', 'GET', '/v1/households/me', revived.status, 'DENY(复活尝试)')

    const refreshDead = await api('/v1/auth/refresh', {
      method: 'POST',
      body: { refresh_token: bRelogin.body.refresh_token }
    })
    eq(refreshDead.status, 401, '9.7 刷新令牌也换不出会话（refresh 同样查 left_at）')
    redteam('refresh_after_removal', 'POST', '/v1/auth/refresh', refreshDead.status, 'DENY(已移除)')

    /* ---------- 10. 户主转移（R4：一户恰一 owner） ---------- */
    console.log('\n10. 户主转移')
    const newOwnerId = joiners[0].user_id
    const tr = await api('/v1/members/owner', {
      method: 'POST',
      token: T,
      body: { user_id: newOwnerId }
    })
    eq(tr.status, 200, '10.1 户主可转移')
    eq(tr.body.owner_user_id, newOwnerId, '10.2 新户主正确')
    eq(tr.body.previous_owner_user_id, ownerId, '10.3 旧户主被降级')
    const afterTr = await api('/v1/members', { token: joiners[0].token })
    const owners = afterTr.body.members.filter((m) => m.role === 'owner')
    eq(owners.length, 1, '10.4 任何时刻恰有 1 个 owner（R4）')
    eq(owners[0].user_id, newOwnerId, '10.5 就是刚转移的那个人')
    eq(afterTr.body.member_count, 7, '10.6 人数未变（8 人里已移除过 B）')
    const oldOwnerRemove = await api(`/v1/members/${newOwnerId}`, { method: 'DELETE', token: T })
    eq(oldOwnerRemove.status, 403, '10.7 被降级后立即失去户主权限')
    redteam('remove_by_demoted', 'DELETE', `/v1/members/${newOwnerId}`, oldOwnerRemove.status, 'DENY(非户主)')
    const oldOwnerLeave = await api('/v1/members/leave', { method: 'POST', token: T, body: {} })
    eq(oldOwnerLeave.status, 200, '10.8 非户主现在可以自己退出')

    /* ---------- 11. 解散：一屏全部收口 ---------- */
    console.log('\n11. 解散家庭')
    const dis = await api('/v1/members/dissolve', { method: 'POST', token: joiners[0].token, body: {} })
    eq(dis.status, 200, '11.1 新户主可解散')
    eq(dis.body.members_left, 6, '11.2 6 个活跃成员全部 left_at（8 人 - 移除的 B - 退出的旧户主）')
    const gone = await api('/v1/households/me', { token: joiners[1].token })
    eq(gone.status, 401, '11.3 解散后成员令牌立即失效')
    redteam('dissolved_household_me', 'GET', '/v1/households/me', gone.status, 'DENY(已解散)')
  } finally {
    await stopServer(server)
  }
}

/* ==================== 邀请码超时（§5.1 第 8 行后半）：独立实例，TTL=1s ==================== */

async function runExpiry() {
  const PORT = Number(process.env.MEMBER_E2E_TTL_PORT || 8146)
  BASE = `http://127.0.0.1:${PORT}`
  const server = startServer(PORT, { INVITE_TTL_S: '1' })
  try {
    await waitReady(PORT, server)
    console.log('\n12. 邀请码超 24h 失效（用 1s TTL 的独立实例验证同一段逻辑）')

    const a = await login('ttl-owner')
    const inv = await api('/v1/members/invites', { method: 'POST', token: a.body.token, body: {} })
    eq(inv.body.expires_in, 1, '12.1 TTL 可被覆盖（仅 e2e；生产默认 24h）')
    const code = inv.body.code

    await new Promise((r) => setTimeout(r, 1500))

    const c = await login('ttl-guest')
    await api('/v1/members/dissolve', { method: 'POST', token: c.body.token, body: {} })
    const expired = await api('/v1/members/join', {
      method: 'POST',
      token: c.body.token,
      body: { code }
    })
    eq(expired.status, 400, '12.2 过期邀请码 100% 失效')
    eq(expired.body.code, 'INVITE_CODE_EXPIRED', '12.3 错误码区分「已过期」')
    ok(/24 小时/.test(String(expired.body.message)), '12.4 中文提示指向 24 小时有效期', expired.body.message)
    redteam('join_code_expired', 'POST', '/v1/members/join', expired.status, 'DENY(码过期)')
  } finally {
    await stopServer(server)
  }
}

let exitCode = 1
try {
  await runMain()
  await runExpiry()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('member-e2e 崩溃：', err)
  exitCode = 1
} finally {
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
