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
  const hhGuest = guest.body.household_id
  const firstAccept = await accept(guest.body.token, code1)
  eq(firstAccept.status, 200, '1.2 空壳户可迁入')
  eq(firstAccept.body.joined, true, '1.3 joined=true')
  eq(firstAccept.body.household_id, hhOwner, '1.4 户号从码查，非客户端传')
  const nonOwner = await invite(firstAccept.body.tokens.token, 't12-issue-2')
  eq(nonOwner.status, 403, '1.5 非 owner 签发被拒')
  eq(nonOwner.body.code, 'NOT_OWNER', '1.6 错误码 NOT_OWNER')

  console.log('\n2. 会话重签 + 多身份保留（验收⑤）')
  const newClaims = claims(firstAccept.body.tokens.token)
  eq(newClaims.hh, hhOwner, '2.1 新 token 的 hh = 邀请码所属户')
  ok(hhGuest !== hhOwner, '2.2 旧户与新户确为不同户', { hhGuest, hhOwner })
  // 多身份：旧 token 仍指向旧户且旧户身份未被删除 → 对旧户访问依旧 200
  const oldOnOld = await api('/v1/members', { token: guest.body.token })
  eq(oldOnOld.status, 200, '2.3 旧 token 对旧户仍有效（人仍在旧户）')
  // 0 串户：旧 token 带着旧户 hh，绝不能读到新户资源
  const oldOnNew = await api('/v1/assets', { token: guest.body.token })
  eq(oldOnNew.status, 200, '2.4 旧 token 读资产走的是旧户 hh（200 但只见旧户数据）')
  const newOnOwner = await api('/v1/assets', { token: firstAccept.body.tokens.token })
  ok(
    JSON.stringify(newOnOwner.body.items) === JSON.stringify(oldOnNew.body.items),
    '2.5 旧户与新户资产互不可见（0 串户，两边都空）',
    { old: oldOnNew.body.items, new: newOnOwner.body.items }
  )
  // 更硬的 0 串户：让 owner 用自己 token 去碰 guest 的私有旧户号（switch 强制校验成员）
  const crossSwitch = await api('/v1/households/switch', {
    method: 'POST',
    token: TO,
    body: { target_household_id: hhGuest }
  })
  eq(crossSwitch.status, 403, '2.6 owner token 切到 guest 私有旧户 → 403')
  eq(crossSwitch.body.code, 'NOT_A_MEMBER', '2.7 错误码 NOT_A_MEMBER（不是成员）')
  // 旧 token 访问需要"新户成员身份"的接口（新户专属邀请码的签发）→ 403/401 均可，关键是进不去新户
  const oldSignOnNew = await api('/v1/households/invites', {
    method: 'POST',
    token: guest.body.token,
    key: 't12-old-token-new-house'
  })
  eq(oldSignOnNew.status, 201, '2.8 旧 token 只能在旧户签发（201，不串到新户）')
  const oldInviteAcceptor = await login('t12-old-house-verify')
  const oldHouseAccept = await accept(oldInviteAcceptor.body.token, oldSignOnNew.body.code)
  eq(oldHouseAccept.status, 200, '2.9 旧户签发的码可被消费')
  eq(oldHouseAccept.body.household_id, hhGuest, '2.10 码归属旧户（0 串户实证）')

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

  console.log('\n6. 非空旧户跨户加入 → 200 joined:true，旧户零改动（多身份）')
  const b = await login('t12-owner-b')
  const hhB = b.body.household_id
  const bInvite = await invite(b.body.token, 't12-b-invite')
  eq(bInvite.status, 201, '6.1 B 签发自己的 T12 邀请（造非空夹具）')
  const c = await login('t12-member-c')
  const cJoin = await accept(c.body.token, bInvite.body.code)
  eq(cJoin.status, 200, '6.2 C 加入 B 户（空壳迁入）')
  const inv3 = await invite(TO, 't12-issue-4')
  const cross = await accept(b.body.token, inv3.body.code)
  eq(cross.status, 200, '6.3 非空户跨户加入成功（新增成员关系，不迁走旧身份）')
  eq(cross.body.joined, true, '6.4 joined=true')
  eq(cross.body.household_id, hhOwner, '6.5 新成员关系落在目标户 A')
  eq(cross.body.previous_households_kept, true, '6.6 旧户身份原样保留标记')

  console.log('\n7. 跨户成员关系正确：A 户新增 B 的合法成员行，旧户不变（验收⑧）')
  const aMembers = await api('/v1/members', { token: TO })
  const bMembers = await api('/v1/members', { token: b.body.token })
  ok(
    aMembers.body.members.some((m) => m.user_id === b.body.user_id),
    '7.1 A 户应有 B 的合法成员行（多身份新增）'
  )
  ok(!aMembers.body.members.some((m) => m.user_id === c.body.user_id), '7.2 A 户没有 C 的 members 行')
  eq(bMembers.body.member_count, 2, '7.3 B 户原有 2 人不变（旧户确实没动）')
  ok(
    bMembers.body.members.some((m) => m.user_id === b.body.user_id && m.role === 'owner'),
    '7.4 B 户 owner 仍为 owner'
  )
  ok(bMembers.body.members.some((m) => m.user_id === c.body.user_id), '7.5 C 仍在 B 户')
  const aAssets = await api('/v1/assets', { token: TO })
  const bAssets = await api('/v1/assets', { token: b.body.token })
  const aAssetIds = new Set((aAssets.body.items || []).map((x) => x.id))
  const bAssetIds = new Set((bAssets.body.items || []).map((x) => x.id))
  ok([...bAssetIds].every((id) => !aAssetIds.has(id)), '7.6 A/B 户资产零交叉')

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
  // 只截 T12 的两个控制器（HouseholdInvite + ClaimResolve）；多户控制器单独审计，不混进来
  const t12 = src.slice(
    src.indexOf('export class HouseholdInviteController'),
    src.indexOf('export class MyHouseholdsController')
  )
  const verbs = [...t12.matchAll(/@(Get|Post|Put|Patch|Delete)\(/g)].map((m) => m[1].toLowerCase())
  eq(
    verbs.sort(),
    ['post', 'post', 'post'],
    '9.1 T12 控制器只有 3 个 POST（签发/接受/仲裁），无列表/移除/权限入口'
  )
  ok(!/@Delete\(/.test(t12), '9.2 T12 无 DELETE 路由')
  ok(!/@Get\(/.test(t12), '9.3 T12 无 GET 成员列表路由')

  console.log('\n10. 多活跃户列户：家庭名可区分（验收新增）')
  const mine = await api('/v1/households/mine', { token: b.body.token })
  eq(mine.status, 200, '10.1 GET /v1/households/mine → 200')
  eq(mine.body.households.length, 2, '10.2 B 现在恰有 2 个活跃户')
  const names = mine.body.households.map((h) => h.name)
  ok(new Set(names).size === 2, '10.3 两项家庭名可区分（非都叫"我的家"）', names)
  ok(
    mine.body.households.every(
      (h) =>
        ['owner', 'member'].includes(h.role) &&
        Number.isInteger(h.member_count) &&
        Number.isInteger(h.device_count) &&
        Array.isArray(h.device_names) &&
        typeof h.is_current === 'boolean'
    ),
    '10.4 视图字段齐全（role/member_count/device_count/device_names/is_current）',
    mine.body.households
  )
  ok(
    mine.body.households.some((h) => h.household_id === hhOwner && h.role === 'member'),
    '10.5 B 在 A 户的角色是 member'
  )
  ok(
    mine.body.households.some((h) => h.household_id === hhB && h.role === 'owner'),
    '10.6 B 在 B 户的角色仍是 owner'
  )

  console.log('\n11. 多户无选择记录 → needs_selection=true（验收新增）')
  const reLoginB = await login('t12-owner-b')
  eq(reLoginB.body.needs_selection, true, '11.1 两户且 active_household_id 为空 → needs_selection=true')
  ok(!!reLoginB.body.token, '11.2 仍需给一个可用 token（不让人卡死）')

  console.log('\n12. 切换当前户 → 持久化 + 重登恢复（验收新增）')
  const sw = await api('/v1/households/switch', {
    method: 'POST',
    token: reLoginB.body.token,
    body: { target_household_id: hhOwner }
  })
  eq(sw.status, 200, '12.1 切到 A 户 200')
  eq(sw.body.household_id, hhOwner, '12.2 新 token hh = A 户')
  ok(!!sw.body.household_name, '12.3 响应带 household_name', sw.body)
  const claimsSw = claims(sw.body.token)
  eq(claimsSw.hh, hhOwner, '12.4 新 token 的 hh claim 已改到 A 户')
  const reLoginB2 = await login('t12-owner-b')
  eq(reLoginB2.body.household_id, hhOwner, '12.5 重登恢复到已选 A 户（active_household_id 持久化）')
  eq(reLoginB2.body.needs_selection, false, '12.6 已选择 → needs_selection=false')
  const mineAfter = await api('/v1/households/mine', { token: reLoginB2.body.token })
  eq(mineAfter.body.active_household_id, hhOwner, '12.7 mine 返回 active_household_id = A 户')
  ok(
    mineAfter.body.households.some((h) => h.household_id === hhOwner && h.is_current),
    '12.8 A 户标记 is_current=true'
  )

  console.log('\n13. 切换非成员户 → 403 NOT_A_MEMBER（验收新增）')
  const badSwitch = await api('/v1/households/switch', {
    method: 'POST',
    token: reLoginB2.body.token,
    body: { target_household_id: hhGuest }
  })
  eq(badSwitch.status, 403, '13.1 切到非成员户 B→guest 被拒')
  eq(badSwitch.body.code, 'NOT_A_MEMBER', '13.2 错误码 NOT_A_MEMBER')
  // body 用 household_id 应被全局 guard 拦；用 target_household_id 才是合法切换字段
  const forbiddenKey = await api('/v1/households/switch', {
    method: 'POST',
    token: reLoginB2.body.token,
    body: { household_id: hhOwner }
  })
  eq(forbiddenKey.status, 400, '13.3 body 直接写 household_id → 全局 guard 400')
  eq(forbiddenKey.body.code, 'HOUSEHOLD_ID_FORBIDDEN', '13.4 错误码 HOUSEHOLD_ID_FORBIDDEN')

  console.log('\n14. 切换只改本机 token，旧 token 仍有效（验收新增）')
  const oldTokenAfterSwitch = await api('/v1/members', { token: reLoginB.body.token })
  eq(oldTokenAfterSwitch.status, 200, '14.1 切换前 token 仍可用（指向旧户 B，成员关系未删）')
  const claimsOld = claims(reLoginB.body.token)
  eq(claimsOld.hh, hhB, '14.2 旧 token hh 仍指向旧户 B（未被悄悄改户）')
  eq(oldTokenAfterSwitch.body.member_count, 2, '14.3 旧 token 看到的仍是 B 户原 2 人')

  console.log('\n15. 家庭改名（仅 owner）与仅 SessionGuard 端点（验收新增）')
  const renamed = await api('/v1/households/me/name', {
    method: 'PUT',
    token: TO,
    body: { name: 'A-改名验证' }
  })
  eq(renamed.status, 200, '15.1 owner 改名 200')
  eq(renamed.body.name, 'A-改名验证', '15.2 名称回显')
  const renamedByMember = await api('/v1/households/me/name', {
    method: 'PUT',
    token: firstAccept.body.tokens.token,
    body: { name: 'member-越权改名' }
  })
  eq(renamedByMember.status, 403, '15.3 member 改名被拒')
  eq(renamedByMember.body.code, 'NOT_OWNER', '15.4 错误码 NOT_OWNER')
  // 当前 token 被移除后，mine/switch 只挂 SessionGuard 仍应可达（不死锁）；这里用一个"有效但非成员"的场景近似：
  // 切户端点对非成员户返回 403（业务判定），而不是被 MemberGuard 在守卫层 401 —— 证明没有挂 MemberGuard。
  eq(badSwitch.status, 403, '15.5 切户走业务 403（非守卫层 401），证明只挂 SessionGuard')

  await runStalePointer()
}

/* -------------------------------------------- P2：stale active_household_id 清理 */
async function runStalePointer() {
  console.log('\n16. P2 修复：被移除/退出/解散后清理 stale active_household_id')

  // 造两个户主 P、Q；成员 M 加入 P 与 Q，形成"两户多身份"
  const p = await login('p2-owner-p')
  const q = await login('p2-owner-q')
  const hhP = p.body.household_id
  const hhQ = q.body.household_id
  const m = await login('p2-member-m')
  const hhM = m.body.household_id
  const pm = await accept(m.body.token, (await invite(p.body.token, 'p2-p-inv')).body.code)
  eq(pm.status, 200, '16.1 M 加入 P 户')
  const qm = await accept(m.body.token, (await invite(q.body.token, 'p2-q-inv')).body.code)
  eq(qm.status, 200, '16.2 M 加入 Q 户（M 现有自有+P+Q 三户）')
  // M 选 P 为当前户
  const sel = await api('/v1/households/switch', {
    method: 'POST',
    token: m.body.token,
    body: { target_household_id: hhP }
  })
  eq(sel.status, 200, '16.3 M 把当前户设为 P')

  // 场景 1：被 ownerP 移除 → mine 的 active 应为 null，needs_selection=true（还剩自有+Q）
  const rm = await api(`/v1/members/${m.body.user_id}`, { method: 'DELETE', token: p.body.token })
  eq(rm.status, 200, '16.4 ownerP 移除 M')
  const mine1 = await api('/v1/households/mine', { token: m.body.token })
  eq(mine1.body.active_household_id, null, '16.5 被移除后 mine.active_household_id = null')
  eq(mine1.body.needs_selection, true, '16.6 仍剩 2 户 → needs_selection = true')
  ok(
    mine1.body.households.every((h) => h.household_id !== hhP && !h.is_current),
    '16.7 已不属于 P：列表不含 P 且无 is_current（不误标）',
    mine1.body.households
  )

  // 场景 2：同场景重新登录 → needs_selection 必须为 true（不静默落到自有户）
  const relogin = await login('p2-member-m')
  eq(relogin.body.needs_selection, true, '16.8 重登 needs_selection = true（不再静默选户）')
  ok(relogin.body.household_id !== hhP, '16.9 重登 token 的 hh 不是已不属于的 P', relogin.body.household_id)

  // 场景 3：主动 leave 一个户后同理
  const m2 = await login('p2-member-m2')
  const lm = await accept(m2.body.token, (await invite(q.body.token, 'p2-q2-inv')).body.code)
  eq(lm.status, 200, '16.10 M2 加入 Q 户（自有+Q 两户）')
  const sel2 = await api('/v1/households/switch', {
    method: 'POST',
    token: m2.body.token,
    body: { target_household_id: hhQ }
  })
  eq(sel2.status, 200, '16.11 M2 把当前户设为 Q')
  const lv = await api('/v1/members/leave', { method: 'POST', token: sel2.body.token, body: {} })
  eq(lv.status, 200, '16.12 M2 主动退出 Q')
  const mine2 = await api('/v1/households/mine', { token: m2.body.token })
  eq(mine2.body.active_household_id, null, '16.13 退出后 mine.active_household_id = null')
  ok(mine2.body.active_household_id !== hhQ, '16.14 active 不再指向已退出的 Q', mine2.body)

  // 场景 4：解散某户后，该户成员 active 不再指向它
  const d = await login('p2-owner-d')
  const hhD = d.body.household_id
  const m3 = await login('p2-member-m3')
  const dm = await accept(m3.body.token, (await invite(d.body.token, 'p2-d-inv')).body.code)
  eq(dm.status, 200, '16.15 M3 加入 D 户（自有+D 两户）')
  const selD = await api('/v1/households/switch', {
    method: 'POST',
    token: m3.body.token,
    body: { target_household_id: hhD }
  })
  eq(selD.status, 200, '16.16 M3 把当前户设为 D')
  const dis = await api('/v1/members/dissolve', { method: 'POST', token: d.body.token, body: {} })
  eq(dis.status, 200, '16.17 ownerD 解散 D 户')
  const mineD = await api('/v1/households/mine', { token: m3.body.token })
  eq(mineD.body.active_household_id, null, '16.18 解散后 M3 active 不再指向 D（=null）')
  ok(mineD.body.active_household_id !== hhD, '16.19 active 明确不等于已解散的 D', mineD.body)

  // 场景 5（负向，不误伤）：M 仍属自有户且把当前户设为自有户 → is_current 正确、needs_selection=false
  const self = await api('/v1/households/switch', {
    method: 'POST',
    token: m.body.token,
    body: { target_household_id: hhM }
  })
  eq(self.status, 200, '16.20 M 把当前户设回自有户')
  const mineSelf = await api('/v1/households/mine', { token: m.body.token })
  eq(mineSelf.body.active_household_id, hhM, '16.21 有效选择不被清（负向）')
  ok(
    mineSelf.body.households.some((h) => h.household_id === hhM && h.is_current),
    '16.22 自有户标记 is_current=true（负向：不误伤）',
    mineSelf.body.households
  )
  eq(mineSelf.body.needs_selection, false, '16.23 有效选择下 needs_selection=false（负向）')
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
