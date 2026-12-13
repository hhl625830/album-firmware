/**
 * qa-multi-household-isolation.mjs — 独立 QA：多活跃户语义下的 0 串户 / 切户 / R4 / 并发
 *
 * 全部走真实 HTTP + 真实 pglite + 真实迁移，不 mock 任何一层。
 * 与工程师自测（member-join-e2e）的分工：自测覆盖"该通的通"，本脚本只做**负面路径**与
 * **主动构造的越权尝试**：
 *   §1 多身份夹具：C 同时在自有户 / A 户 / B 户，A/B 的旧数据必须零改动
 *   §2 0 串户矩阵：5 个 token × 他户资产/设备/成员/上传票 → 404 且与随机 uuid 同形（不泄露存在性）
 *   §3 uploads 的 household_id 注入（body/header）→ 400
 *   §4 switch 边界（非成员 / 字段名 / 持久化 / refresh 不改户 / 旧 token 不被改）
 *   §5 needs_selection 语义（多户无记录=true，单户=false）
 *   §6 R4（一户恰一 owner）：API 层造多 owner / 无 owner 的所有路径
 *   §7 并发：同一人两码并发入两户、两人抢同一码、切户与在途上传并发
 *   §8 GET /v1/households/mine 只回元数据（不得回资产内容/SN/凭据）
 *
 * 运行：node test/qa-multi-household-isolation.mjs（需先 npm run build）
 */
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-mh-iso-'))
const PORT = Number(process.env.QA_MH_ISO_PORT || 8187)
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
  const headers = { 'content-type': 'application/json', ...(opts.headers || {}) }
  if (opts.token) headers.authorization = (opts.scheme || 'Bearer') + ' ' + opts.token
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
const claims = (t) => JSON.parse(Buffer.from(t.split('.')[1], 'base64url').toString())
const sha256 = (s) => createHash('sha256').update(s).digest('hex')
const ticketBody = (seed, bytes = 1024) => ({
  bytes,
  content_sha256: sha256(seed),
  captured_at: '2026-12-01T10:00:00Z',
  layers: [
    { layer: 'L0', width: 640, height: 480 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
})
const RANDOM_UUID = '00000000-0000-4000-8000-00000deadbee'

/** 真把三层字节 PUT 上去再 confirm：只有 verified 资产才能取 download-url */
async function uploadConfirmed(token, seed) {
  const ticket = await newTicket(token, seed)
  const etags = {}
  const bytes = Buffer.from('QA-isolation-' + seed)
  for (const p of ticket.body?.puts || []) {
    const res = await fetch(p.url, { method: 'PUT', headers: p.headers, body: bytes })
    etags[p.layer] = res.headers.get('etag') || ''
  }
  const confirm = await api(`/v1/assets/${ticket.body?.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: ticket.body?.upload_id, etags }
  })
  return { ticket, confirm }
}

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
    JWT_SECRET: 'qa-mh-iso-secret',
    STORAGE_SECRET: 'qa-mh-iso-secret',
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

async function waitReady() {
  for (let i = 0; i < 100; i++) {
    try {
      if ((await fetch(BASE + '/healthz')).ok) return
    } catch {
      /* not up */
    }
    if (i === 99) throw new Error('服务未就绪：\n' + log)
    await new Promise((r) => setTimeout(r, 250))
  }
}

async function newTicket(token, seed, bytes) {
  const r = await api('/v1/uploads/tickets', { method: 'POST', token, body: ticketBody(seed, bytes) })
  return r
}
async function claimDevice(token, sn) {
  const code = await api('/v1/devices/claim-code', { method: 'POST', token, body: {} })
  const claimed = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: code.body?.code, sn, name: '相框-' + sn.slice(-2) }
  })
  return {
    codeRes: code,
    claimRes: claimed,
    deviceId: claimed.body?.device_id,
    secret: claimed.body?.device_secret
  }
}
const assetIds = async (token) =>
  ((await api('/v1/assets?limit=50', { token })).body?.items || []).map((a) => a.asset_id)
const memberIds = async (token) =>
  ((await api('/v1/members', { token })).body?.members || []).map((m) => m.user_id).sort()

async function run() {
  /* ====================================================== §1 夹具 */
  console.log('\n§1 多身份夹具（3 户 4 账号，C 同时在自有/A/B）')
  const ownerA = await login('mh-a-owner')
  const ownerB = await login('mh-b-owner')
  const guestC = await login('mh-c-guest')
  const strangerD = await login('mh-d-stranger')
  const ids = {
    A: ownerA.body.user_id,
    B: ownerB.body.user_id,
    C: guestC.body.user_id,
    D: strangerD.body.user_id
  }
  const hh = { A: ownerA.body.household_id, B: ownerB.body.household_id, C: guestC.body.household_id, D: strangerD.body.household_id }
  ok(new Set(Object.values(hh)).size === 4, '1.1 四个账号各有一个户且互不相同', hh)

  // A 户先造出"存量数据"：1 台相框 + 1 张照片；用于证明"旧户零改动"
  const aDev = await claimDevice(ownerA.body.token, 'MH-ISO-A-SN')
  eq(aDev.claimRes.status, 200, '1.2 A 户绑定相框 200')
  const aUp0 = await uploadConfirmed(ownerA.body.token, 'A-asset-1')
  eq(aUp0.ticket.status, 201, '1.3 A 户建照片 201')
  eq(aUp0.confirm.status < 300, true, '1.3b A 户照片确认完成（verified，后续可作正面基线）', aUp0.confirm)
  const aTicket0 = aUp0.ticket
  const summaryABefore = (await api('/v1/households/me', { token: ownerA.body.token })).body
  const assetsABefore = await assetIds(ownerA.body.token)
  eq(assetsABefore.length, 1, '1.4 夹具：A 户 1 张照片')
  const summaryBBefore = (await api('/v1/households/me', { token: ownerB.body.token })).body
  const assetsBBefore = await assetIds(ownerB.body.token)

  const invA = await api('/v1/members/invites', { method: 'POST', token: ownerA.body.token, body: {} })
  eq(invA.status, 200, '1.5 A 户签发成员邀请码 200（V1.7 签发路由无 5/60s 额度限制）')
  const accA = await api(`/v1/households/invites/${invA.body.code}/accept`, {
    method: 'POST',
    token: guestC.body.token,
    body: {}
  })
  eq(accA.status, 200, '1.6 C 加入 A 户 200')
  eq(accA.body.joined, true, '1.7 joined=true')
  eq(accA.body.household_id, hh.A, '1.8 C 的新身份落在 A 户（码决定归属）')
  eq(accA.body.previous_households_kept, true, '1.9 响应显式声明旧户身份保留')
  const TCA = accA.body.tokens.token
  const RCA = accA.body.tokens.refresh_token
  eq(claims(TCA).hh, hh.A, '1.10 TCA 的 hh claim = A 户')

  const invB = await api('/v1/members/invites', { method: 'POST', token: ownerB.body.token, body: {} })
  const accB = await api(`/v1/households/invites/${invB.body.code}/accept`, {
    method: 'POST',
    token: TCA, // 用"属于 A 的 token"再加入 B：身份取 sub，归属取码
    body: {}
  })
  eq(accB.status, 200, '1.11 C 用 A 户 token 加入 B 户 200（多身份新增）')
  eq(accB.body.household_id, hh.B, '1.12 第二个身份落在 B 户')
  const TCB = accB.body.tokens.token
  const TCB_refresh = accB.body.tokens.refresh_token
  eq(claims(TCB).hh, hh.B, '1.13 TCB 的 hh claim = B 户')
  const TC0 = guestC.body.token // C 自有的户（登录时自动建的）

  // 旧户零改动：A/B 成员、相框、照片、命令、户名
  const summaryAAfter = (await api('/v1/households/me', { token: ownerA.body.token })).body
  eq(summaryAAfter.name, summaryABefore.name, '1.14 A 户名原样（C 迁入不改旧户名）')
  eq(summaryAAfter.devices, summaryABefore.devices, '1.15 A 户相框原样（逐字段）')
  eq(summaryAAfter.member_count, 2, '1.16 A 户人数 1→2（只增一行成员关系）')
  ok(
    summaryAAfter.members.some((m) => m.user_id === ids.C && m.role === 'member'),
    '1.17 C 在 A 户是 member（不是 owner）'
  )
  ok(
    summaryAAfter.members.some((m) => m.user_id === ids.A && m.role === 'owner'),
    '1.18 A 户原 owner 仍是 owner'
  )
  eq(await assetIds(ownerA.body.token), assetsABefore, '1.19 A 户资产列表原样')
  const summaryBAfter = (await api('/v1/households/me', { token: ownerB.body.token })).body
  eq(summaryBAfter.name, summaryBBefore.name, '1.20 B 户名原样')
  eq(summaryBAfter.devices, summaryBBefore.devices, '1.21 B 户相框原样')
  eq(await assetIds(ownerB.body.token), assetsBBefore, '1.22 B 户资产列表原样')
  eq(await memberIds(TCA), [ids.A, ids.C].sort(), '1.23 TCA 看到的是 A 户成员（A owner + C）')
  eq(await memberIds(TCB), [ids.B, ids.C].sort(), '1.24 TCB 看到的是 B 户成员')
  eq(await memberIds(TC0), [ids.C], '1.25 TC0 看到的是 C 自有户（1 人，未被两个新家污染）')
  const cOwnSummary = (await api('/v1/households/me', { token: TC0 })).body
  eq(cOwnSummary.members.length, 1, '1.26 C 自有户成员数仍为 1')
  ok(cOwnSummary.name !== summaryAAfter.name && cOwnSummary.name !== summaryBAfter.name, '1.27 三户户名可区分', [
    cOwnSummary.name,
    summaryAAfter.name,
    summaryBAfter.name
  ])

  // 补齐各户资产/设备（0 串户矩阵要用真实 id）
  const a2 = await newTicket(ownerA.body.token, 'A-asset-2')
  const b1 = await newTicket(ownerB.body.token, 'B-asset-1')
  const c1 = await newTicket(TC0, 'C-asset-1')
  const bDev = await claimDevice(ownerB.body.token, 'MH-ISO-B-SN')
  const cDev = await claimDevice(TC0, 'MH-ISO-C-SN')
  const assetsByHh = {
    [hh.A]: [aTicket0.body.asset_id, a2.body.asset_id],
    [hh.B]: [b1.body.asset_id],
    [hh.C]: [c1.body.asset_id]
  }
  const devicesByHh = {
    [hh.A]: aDev.deviceId,
    [hh.B]: bDev.deviceId,
    [hh.C]: cDev.deviceId
  }
  const deviceTokens = {}
  for (const [name, d, h] of [
    ['A', aDev, hh.A],
    ['B', bDev, hh.B],
    ['C', cDev, hh.C]
  ]) {
    const tok = await api('/v1/devices/token', {
      method: 'POST',
      body: { device_id: d.deviceId, secret: d.secret }
    })
    eq(tok.status, 200, `1.28 ${name} 户设备换到设备令牌`)
    eq(tok.body.household_id, h, `1.29 ${name} 户设备令牌的户号正确`)
    deviceTokens[name] = tok.body.token
  }

  /* ====================================================== §2 0 串户矩阵 */
  console.log('\n§2 0 串户矩阵（每 token 打他户资产/设备/成员/上传票）')
  const IDENT = [
    { name: 'A-owner', token: ownerA.body.token, hh: hh.A, role: 'owner' },
    { name: 'B-owner', token: ownerB.body.token, hh: hh.B, role: 'owner' },
    { name: 'C@own', token: TC0, hh: hh.C, role: 'owner' },
    { name: 'C@A', token: TCA, hh: hh.A, role: 'member' },
    { name: 'C@B', token: TCB, hh: hh.B, role: 'member' }
  ]
  for (const id of IDENT) {
    const ownAssets = await assetIds(id.token)
    // 用副本排序：直接 .sort() 会就地改写共享夹具 assetsByHh，导致后续 [0] 可能取到未 confirm 的资产
    eq([...ownAssets].sort(), [...(assetsByHh[id.hh] || [])].sort(), `2.x ${id.name} 的资产列表 == 本户资产，零交叉`)
    const ownMembers = await memberIds(id.token)
    const expectMembers = [ids.A, ids.B, ids.C].filter((u) => {
      if (id.hh === hh.A) return u === ids.A || u === ids.C
      if (id.hh === hh.B) return u === ids.B || u === ids.C
      return u === ids.C
    }).sort()
    eq(ownMembers, expectMembers, `2.x ${id.name} 的成员列表 == 本户成员，零交叉`)

    const mismatches = []
    for (const [otherHh, list] of Object.entries(assetsByHh)) {
      if (otherHh === id.hh) continue
      for (const aid of list) {
        const fav = await api(`/v1/assets/${aid}/favorite`, { method: 'POST', token: id.token, body: { favorite: true } })
        if (!(fav.status === 404 && fav.body?.code === 'ASSET_NOT_FOUND')) {
          mismatches.push(`favorite ${aid.slice(0, 8)} → ${fav.status} ${fav.body?.code}`)
        }
        const del = await api(`/v1/assets/${aid}`, { method: 'DELETE', token: id.token })
        if (!(del.status === 404 && del.body?.code === 'ASSET_NOT_FOUND')) {
          mismatches.push(`delete ${aid.slice(0, 8)} → ${del.status} ${del.body?.code}`)
        }
        const confirm = await api(`/v1/assets/${aid}/confirm`, {
          method: 'POST',
          token: id.token,
          body: { upload_id: RANDOM_UUID, etags: { L0: '', L1: '', L2: '' } }
        })
        if (!(confirm.status === 404 && confirm.body?.code === 'UPLOAD_NOT_FOUND')) {
          mismatches.push(`confirm ${aid.slice(0, 8)} → ${confirm.status} ${confirm.body?.code}`)
        }
      }
    }
    for (const [otherHh, did] of Object.entries(devicesByHh)) {
      if (otherHh === id.hh) continue
      const ren = await api(`/v1/devices/${did}`, { method: 'PUT', token: id.token, body: { name: '劫持' } })
      if (!(ren.status === 404 && ren.body?.code === 'DEVICE_NOT_FOUND')) {
        mismatches.push(`rename device → ${ren.status} ${ren.body?.code}`)
      }
      const unb = await api(`/v1/devices/${did}/unbind`, { method: 'POST', token: id.token, body: {} })
      if (!(unb.status === 404 && unb.body?.code === 'DEVICE_NOT_FOUND')) {
        mismatches.push(`unbind device → ${unb.status} ${unb.body?.code}`)
      }
      const disp = await api(`/v1/devices/${did}/display`, {
        method: 'POST',
        token: id.token,
        body: { asset_id: (assetsByHh[id.hh] || [])[0] }
      })
      if (!(disp.status === 404 && disp.body?.code === 'DEVICE_NOT_FOUND')) {
        mismatches.push(`display device → ${disp.status} ${disp.body?.code}`)
      }
    }
    // 成员治理：拿别人的 user_id 尝试移除 / 转移
    for (const otherU of [ids.A, ids.B, ids.C, ids.D]) {
      if ((id.hh === hh.A && (otherU === ids.A || otherU === ids.C)) ||
          (id.hh === hh.B && (otherU === ids.B || otherU === ids.C)) ||
          (id.hh === hh.C && otherU === ids.C)) {
        continue // 本户成员不算"跨户"
      }
      const rm = await api(`/v1/members/${otherU}`, { method: 'DELETE', token: id.token })
      const isOwner = id.role === 'owner'
      if (isOwner && !(rm.status === 404 && rm.body?.code === 'MEMBER_NOT_FOUND')) {
        mismatches.push(`remove member → ${rm.status} ${rm.body?.code}`)
      }
      if (!isOwner && !(rm.status === 403 && rm.body?.code === 'OWNER_ONLY')) {
        mismatches.push(`member remove → ${rm.status} ${rm.body?.code}`)
      }
      const tr = await api('/v1/members/owner', {
        method: 'POST',
        token: id.token,
        body: { user_id: otherU }
      })
      if (isOwner && !(tr.status === 409 && tr.body?.code === 'MEMBER_GONE')) {
        mismatches.push(`transfer to foreign → ${tr.status} ${tr.body?.code}`)
      }
      if (!isOwner && !(tr.status === 403 && tr.body?.code === 'OWNER_ONLY')) {
        mismatches.push(`member transfer → ${tr.status} ${tr.body?.code}`)
      }
    }
    ok(mismatches.length === 0, `2.x ${id.name} 对他户资源/设备/成员的 ${mismatches.length === 0 ? '全部' : '!'}越权尝试均被拒`, mismatches.slice(0, 12))
    if (mismatches.length) console.log('     漏网：\n       ' + mismatches.join('\n       '))
  }

  // 存在性不泄露：他户 id 与随机 uuid 的响应形状必须一致
  console.log('\n§2b 不泄露存在性（他户 id 与随机 uuid 同形）')
  const favForeign = await api(`/v1/assets/${assetsByHh[hh.B][0]}/favorite`, {
    method: 'POST',
    token: ownerA.body.token,
    body: { favorite: true }
  })
  const favRandom = await api(`/v1/assets/${RANDOM_UUID}/favorite`, {
    method: 'POST',
    token: ownerA.body.token,
    body: { favorite: true }
  })
  eq({ s: favForeign.status, c: favForeign.body?.code }, { s: favRandom.status, c: favRandom.body?.code }, '2b.1 他户资产 id 与随机 uuid 响应完全同形')
  const renForeign = await api(`/v1/devices/${devicesByHh[hh.B]}`, { method: 'PUT', token: ownerA.body.token, body: { name: 'x' } })
  const renRandom = await api(`/v1/devices/${RANDOM_UUID}`, { method: 'PUT', token: ownerA.body.token, body: { name: 'x' } })
  eq({ s: renForeign.status, c: renForeign.body?.code }, { s: renRandom.status, c: renRandom.body?.code }, '2b.2 他户设备 id 与随机 uuid 响应完全同形')
  const rmForeign = await api(`/v1/members/${ids.B}`, { method: 'DELETE', token: ownerA.body.token })
  const rmRandom = await api(`/v1/members/${RANDOM_UUID}`, { method: 'DELETE', token: ownerA.body.token })
  eq({ s: rmForeign.status, c: rmForeign.body?.code }, { s: rmRandom.status, c: rmRandom.body?.code }, '2b.3 他户成员 id 与随机 uuid 响应完全同形')

  // 上传票：同 sha 不跨户复用（dedup 必须带 household_id）
  console.log('\n§2c 上传票不跨户：同 sha 在他户不会复用我的 asset_id')
  const bListBefore = await assetIds(ownerB.body.token)
  const crossSha = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: ownerB.body.token,
    body: ticketBody('A-asset-2') // A 户已存在的 sha
  })
  eq(crossSha.status, 201, '2c.1 B 户用 A 户已存在的 sha 申请上传票 201')
  eq(crossSha.body.deduped, false, '2c.2 不跨户去重（deduped=false）')
  ok(!assetsByHh[hh.A].includes(crossSha.body.asset_id), '2c.3 新 asset_id 不属于 A 户')
  eq([...(await assetIds(ownerA.body.token))].sort(), [...assetsByHh[hh.A]].sort(), '2c.4 A 户资产列表未被 B 的上传改动')
  ok((await assetIds(ownerB.body.token)).length === bListBefore.length + 1, '2c.5 B 户新增了自己的一张（同 sha 允许各户各存一份）')

  // 设备令牌只能取本户资产
  console.log('\n§2d 设备令牌（DeviceGuard）同样不跨户')
  const devCross = await api(`/v1/assets/${assetsByHh[hh.B][0]}/download-url?layer=L1`, {
    token: deviceTokens.A,
    scheme: 'Device'
  })
  eq({ s: devCross.status, c: devCross.body?.code }, { s: 404, c: 'ASSET_NOT_FOUND' }, '2d.1 A 户设备取 B 户资产 → 404 ASSET_NOT_FOUND')
  const devOwn = await api(`/v1/assets/${assetsByHh[hh.A][0]}/download-url?layer=L1`, {
    token: deviceTokens.A,
    scheme: 'Device'
  })
  ok(devOwn.status < 300, '2d.2 A 户设备取 A 户资产 → 2xx（正面基线）', { s: devOwn.status, b: devOwn.body })

  /* ====================================================== §3 household_id 注入 */
  console.log('\n§3 归属字段注入一律 400（全局 guard）')
  const injectBody = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: TCA,
    body: { ...ticketBody('inject-1'), household_id: hh.B }
  })
  eq({ s: injectBody.status, c: injectBody.body?.code }, { s: 400, c: 'HOUSEHOLD_ID_FORBIDDEN' }, '3.1 body.household_id → 400')
  const injectHeader = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: TCA,
    headers: { household_id: hh.B },
    body: ticketBody('inject-2')
  })
  eq({ s: injectHeader.status, c: injectHeader.body?.code }, { s: 400, c: 'HOUSEHOLD_ID_FORBIDDEN' }, '3.2 header.household_id → 400')
  const injectNested = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: TCA,
    body: { ...ticketBody('inject-3'), place: { name: 'x', householdId: hh.B } }
  })
  eq({ s: injectNested.status, c: injectNested.body?.code }, { s: 400, c: 'HOUSEHOLD_ID_FORBIDDEN' }, '3.3 嵌套 householdId → 400')
  const injectSwitch = await api('/v1/households/switch', {
    method: 'POST',
    token: TCA,
    body: { household_id: hh.B }
  })
  eq({ s: injectSwitch.status, c: injectSwitch.body?.code }, { s: 400, c: 'HOUSEHOLD_ID_FORBIDDEN' }, '3.4 switch 用 household_id 字段 → 400（必须用 target_household_id）')

  /* ====================================================== §4 switch 边界 */
  console.log('\n§4 切户边界')
  const cMine0 = await api('/v1/households/mine', { token: TCA })
  eq(cMine0.status, 200, '4.1 mine 200')
  eq(cMine0.body.households.length, 3, '4.2 C 有 3 个活跃户')
  eq(cMine0.body.active_household_id, null, '4.3 多户且无选择记录 → active_household_id = null')
  eq(cMine0.body.needs_selection, true, '4.4 needs_selection = true（强制显式选一次）')

  const sw = await api('/v1/households/switch', { method: 'POST', token: TCA, body: { target_household_id: hh.B } })
  eq(sw.status, 200, '4.5 切到 B 户 200')
  eq(sw.body.household_id, hh.B, '4.6 响应 household_id = B')
  eq(claims(sw.body.token).hh, hh.B, '4.7 新 token hh claim = B')
  eq(sw.body.household_name, summaryBAfter.name, '4.8 响应带 B 户户名（客户端可立即刷新标题）')
  const cMine1 = await api('/v1/households/mine', { token: sw.body.token })
  eq(cMine1.body.active_household_id, hh.B, '4.9 active_household_id 已持久化为 B')
  eq(cMine1.body.needs_selection, false, '4.10 显式选择后 needs_selection = false')
  ok(cMine1.body.households.find((h) => h.household_id === hh.B)?.is_current === true, '4.11 B 标记 is_current')
  ok(cMine1.body.households.find((h) => h.household_id === hh.A)?.is_current === false, '4.12 A 不再是 is_current')

  // 旧 token 不被悄悄改户（另一台设备的在途会话）
  eq(claims(TCA).hh, hh.A, '4.13 切户不改写旧 token 的 hh claim')
  const tcaAfterSwitch = await api('/v1/members', { token: TCA })
  eq(tcaAfterSwitch.status, 200, '4.14 旧 token（指 A）仍可用')
  eq(tcaAfterSwitch.body.member_count, 2, '4.15 旧 token 看到的是 A 户（2 人），不是 B')

  // refresh 不改户：用 A 户 refresh 刷新，hh 仍是 A；且不改变 active_household_id
  const refA = await api('/v1/auth/refresh', { method: 'POST', body: { refresh_token: RCA } })
  eq(refA.status < 300, true, '4.16 A 户 refresh 可用', refA)
  eq(claims(refA.body.token).hh, hh.A, '4.17 refresh 后 hh 仍为 A（不改户）')
  const mineAfterRefresh = await api('/v1/households/mine', { token: refA.body.token })
  eq(mineAfterRefresh.body.active_household_id, hh.B, '4.18 refresh 不改变 active_household_id（仍是用户显式选的 B）')

  // 切到非成员户 / 他人户 / 已退出户
  const swStranger = await api('/v1/households/switch', { method: 'POST', token: TCA, body: { target_household_id: hh.D } })
  eq({ s: swStranger.status, c: swStranger.body?.code }, { s: 403, c: 'NOT_A_MEMBER' }, '4.19 切到他人户 → 403 NOT_A_MEMBER')
  const swRandom = await api('/v1/households/switch', { method: 'POST', token: TCA, body: { target_household_id: RANDOM_UUID } })
  eq({ s: swRandom.status, c: swRandom.body?.code }, { s: 403, c: 'NOT_A_MEMBER' }, '4.20 切到不存在的户 → 403 NOT_A_MEMBER（不泄露存在性）')
  const swNoBody = await api('/v1/households/switch', { method: 'POST', token: TCA, body: {} })
  eq({ s: swNoBody.status, c: swNoBody.body?.code }, { s: 400, c: 'INVALID_ARGUMENT' }, '4.21 缺 target_household_id → 400')
  const swBadUuid = await api('/v1/households/switch', { method: 'POST', token: TCA, body: { target_household_id: 'not-uuid' } })
  eq({ s: swBadUuid.status, c: swBadUuid.body?.code }, { s: 400, c: 'INVALID_ARGUMENT' }, '4.22 target_household_id 非 uuid → 400')
  const swOwn = await api('/v1/households/switch', { method: 'POST', token: TCA, body: { target_household_id: hh.C } })
  eq(swOwn.status, 200, '4.23 切回自有户 200')
  // C 退出 B → 再切 B 必须 403（当前 token 指向自有户，不受影响）
  const leaveB = await api('/v1/members/leave', { method: 'POST', token: TCB, body: {} })
  eq(leaveB.status, 200, '4.24 C 退出 B 户 200（member 可退出）')
  const swLeft = await api('/v1/households/switch', { method: 'POST', token: swOwn.body.token, body: { target_household_id: hh.B } })
  eq({ s: swLeft.status, c: swLeft.body?.code }, { s: 403, c: 'NOT_A_MEMBER' }, '4.25 切到"已退出的户" → 403 NOT_A_MEMBER')
  const mineAfterLeave = await api('/v1/households/mine', { token: swOwn.body.token })
  eq(mineAfterLeave.body.households.length, 2, '4.26 退出 B 后活跃户 3→2')
  eq(mineAfterLeave.body.households.some((h) => h.household_id === hh.B), false, '4.27 mine 不再列出 B')

  // 退出 B 后重新加入（§7 的"切户并发"要一个有效的 B 身份）
  const invB4 = await api('/v1/members/invites', { method: 'POST', token: ownerB.body.token, body: {} })
  const rejoinB = await api(`/v1/households/invites/${invB4.body.code}/accept`, {
    method: 'POST',
    token: swOwn.body.token,
    body: {}
  })
  eq(rejoinB.status, 200, '4.28 C 重新加入 B 户 200（退出后可再入，不是拉黑）')
  eq(rejoinB.body.joined, true, '4.29 重新加入 joined=true')
  const TCB2 = rejoinB.body.tokens.token
  eq(claims(TCB2).hh, hh.B, '4.30 新 B 户 token 的 hh = B')

  /* ====================================================== §5 needs_selection */
  console.log('\n§5 needs_selection 语义')
  // 5A 多户 + active_household_id 为 NULL → true
  const guestN = await login('mh-n-needs')
  const invA5 = await api('/v1/members/invites', { method: 'POST', token: ownerA.body.token, body: {} })
  const nJoinA = await api(`/v1/households/invites/${invA5.body.code}/accept`, {
    method: 'POST',
    token: guestN.body.token,
    body: {}
  })
  eq(nJoinA.status, 200, '5.1 N 加入 A 户 200')
  const invB5 = await api('/v1/members/invites', { method: 'POST', token: ownerB.body.token, body: {} })
  const nJoinB = await api(`/v1/households/invites/${invB5.body.code}/accept`, {
    method: 'POST',
    token: nJoinA.body.tokens.token,
    body: {}
  })
  eq(nJoinB.status, 200, '5.2 N 再加入 B 户 200')
  const mineN = await api('/v1/households/mine', { token: nJoinB.body.tokens.token })
  eq(mineN.body.active_household_id, null, '5.3 从未显式选户 → active_household_id = null')
  eq(mineN.body.needs_selection, true, '5.4 多户 + NULL 记录 → needs_selection = true')
  const reloginN = await login('mh-n-needs')
  eq(reloginN.body.needs_selection, true, '5.5 多户 + NULL 记录时登录返回 needs_selection = true（强制选一次）')
  ok(!!reloginN.body.token, '5.6 仍给可用 token（不让人卡死）')
  ok([hh.A, hh.B, guestN.body.household_id].includes(reloginN.body.household_id), '5.7 登录返回的户在"自己确实属于的户"里')
  const nSwitch = await api('/v1/households/switch', { method: 'POST', token: reloginN.body.token, body: { target_household_id: hh.A } })
  eq(nSwitch.status, 200, '5.8 N 显式选 A 户 200')
  const reloginN2 = await login('mh-n-needs')
  eq(reloginN2.body.needs_selection, false, '5.9 已显式选择 → 登录 needs_selection = false')
  eq(reloginN2.body.household_id, hh.A, '5.10 登录恢复到已选 A 户（持久化生效）')

  // 5B 单户用户不强制选
  eq(ownerA.body.needs_selection, false, '5.11 单户 owner needs_selection=false')
  const reloginA = await login('mh-a-owner')
  eq(reloginA.body.needs_selection, false, '5.12 单户重登 needs_selection=false')
  eq(reloginA.body.household_id, hh.A, '5.13 单户重登恢复原户')
  // 先解散自有户、只剩一个户的极端路径
  const guestE = await login('mh-e-single')
  const dissolveE = await api('/v1/members/dissolve', { method: 'POST', token: guestE.body.token, body: {} })
  eq(dissolveE.status, 200, '5.14 E 解散自有户 200')
  const invA6 = await api('/v1/members/invites', { method: 'POST', token: ownerA.body.token, body: {} })
  const accE = await api(`/v1/households/invites/${invA6.body.code}/accept`, {
    method: 'POST',
    token: guestE.body.token,
    body: {}
  })
  eq(accE.status, 200, '5.15 E 带着已解散户的 token 迁入 A 户 200（accept 只挂 SessionGuard）')
  const reloginE = await login('mh-e-single')
  eq(reloginE.body.household_id, hh.A, '5.16 E 现在只有 1 个活跃户（A）')
  eq(reloginE.body.needs_selection, false, '5.17 单户不强制选户（needs_selection=false）')
  eq(reloginE.body.member_active, true, '5.18 member_active=true')

  // 5C [P2 已修复] active_household_id 被移除后清理，不再 stale
  console.log('\n§5c [P2 已修复] stale active_household_id（被移除后清理选择记录）')
  const guestS = await login('mh-s-stale')
  const invA7 = await api('/v1/members/invites', { method: 'POST', token: ownerA.body.token, body: {} })
  const sJoinA = await api(`/v1/households/invites/${invA7.body.code}/accept`, {
    method: 'POST',
    token: guestS.body.token,
    body: {}
  })
  eq(sJoinA.status, 200, '5c.1 S 加入 A 户 200')
  const sSwitch = await api('/v1/households/switch', { method: 'POST', token: sJoinA.body.tokens.token, body: { target_household_id: hh.A } })
  eq(sSwitch.status, 200, '5c.2 S 选择 A 为当前户 200（users.active_household_id = A）')
  const sRemove = await api(`/v1/members/${guestS.body.user_id}`, { method: 'DELETE', token: ownerA.body.token })
  eq(sRemove.status, 200, '5c.3 ownerA 移除 S 200')
  const sMine = await api('/v1/households/mine', { token: guestS.body.token })
  eq(sMine.body.active_household_id, null, '5c.4 被移除后 active_household_id 已清为 null（不再指向已不属于的 A 户）')
  eq(sMine.body.households.every((h) => h.is_current === false), true, '5c.5 mine 里没有 is_current=true 的项（指针已清）')
  const sRelogin = await login('mh-s-stale')
  // S 只剩自有户（1 户）→ 单户不弹选户，needs_selection=false 是正确结果；
  // "多户剩 2 户 → needs_selection=true" 的强制重选场景见 member-join-e2e §16。
  eq(sRelogin.body.needs_selection, false, '5c.6 只剩自有户 → needs_selection=false（单户不弹选户）')
  ok(sRelogin.body.household_id !== hh.A, '5c.7 登录落到自有户（不指向已不属于的 A）', sRelogin.body.household_id)
  const sRevoked = await api('/v1/households/me', { token: sRelogin.body.token })
  ok(sRevoked.status === 200, '5c.8 落到自有户的会话可用（自有户仍是合法身份）', sRevoked.status)
  const sOnA = await api('/v1/households/me', { token: sSwitch.body.token })
  eq({ s: sOnA.status, c: sOnA.body?.code }, { s: 401, c: 'MEMBER_REVOKED' }, '5c.9 S 的旧 token 打 A 户 → 401 MEMBER_REVOKED（授权仍正确，无串户）')

  /* ====================================================== §6 R4 */
  console.log('\n§6 R4 一户恰一 owner（DROP 的是 R5，不是 R4）')
  const leaveOwner = await api('/v1/members/leave', { method: 'POST', token: ownerA.body.token, body: {} })
  eq({ s: leaveOwner.status, c: leaveOwner.body?.code }, { s: 409, c: 'OWNER_CANNOT_LEAVE' }, '6.1 owner 直接退出被拒（否则立刻无主户）')
  const removeSelf = await api(`/v1/members/${ids.A}`, { method: 'DELETE', token: ownerA.body.token })
  eq({ s: removeSelf.status, c: removeSelf.body?.code }, { s: 400, c: 'CANNOT_REMOVE_SELF' }, '6.2 owner 移除自己被拒')
  const transferStranger = await api('/v1/members/owner', { method: 'POST', token: ownerA.body.token, body: { user_id: ids.D } })
  eq({ s: transferStranger.status, c: transferStranger.body?.code }, { s: 409, c: 'MEMBER_GONE' }, '6.3 转移给非本户成员被拒')
  const transferByMember = await api('/v1/members/owner', { method: 'POST', token: TCA, body: { user_id: ids.A } })
  eq({ s: transferByMember.status, c: transferByMember.body?.code }, { s: 403, c: 'OWNER_ONLY' }, '6.4 member 不能转移户主')
  const swA = await api('/v1/households/switch', { method: 'POST', token: TCA, body: { target_household_id: hh.A } })
  eq(swA.status, 200, '6.5 C 把会话切到 A 户（拿 A 户 token）')
  const TA_A = swA.body.token
  const trOk = await api('/v1/members/owner', { method: 'POST', token: ownerA.body.token, body: { user_id: ids.C } })
  eq(trOk.status, 200, '6.6 A→C 转移户主成功（单事务先降后升）')
  const aMembersNow = (await api('/v1/members', { token: ownerA.body.token })).body.members
  const ownersNow = aMembersNow.filter((m) => m.role === 'owner')
  eq(ownersNow.length, 1, '6.7 转移后 A 户恰有 1 个 owner')
  eq(ownersNow[0]?.user_id, ids.C, '6.8 新 owner 是 C')
  const oldOwnerInvite = await api('/v1/members/invites', { method: 'POST', token: ownerA.body.token, body: {} })
  eq(oldOwnerInvite.status, 403, '6.9 降级后的旧 owner 不能再签发（role 每请求查库）', oldOwnerInvite.body)
  ok(
    ['NOT_OWNER', 'OWNER_ONLY'].includes(oldOwnerInvite.body?.code),
    '6.9b 拒绝码为 NOT_OWNER / OWNER_ONLY（两条签发路由各用自己的码）',
    oldOwnerInvite.body?.code
  )
  const transferBack = await api('/v1/members/owner', { method: 'POST', token: TA_A, body: { user_id: ids.A } })
  eq(transferBack.status, 200, '6.10 C（新 owner）把户主转回 A 成功')
  const ownersBack = (await api('/v1/members', { token: ownerA.body.token })).body.members.filter((m) => m.role === 'owner')
  eq(ownersBack.length, 1, '6.11 转回后仍恰 1 个 owner')
  eq(ownersBack[0]?.user_id, ids.A, '6.12 owner 回到 A')

  /* ====================================================== §7 并发 */
  console.log('\n§7 并发与竞态')
  // 7a 同一人并发用两个不同邀请码加入两个户
  const guestF = await login('mh-f-concurrent')
  const invA3 = await api('/v1/members/invites', { method: 'POST', token: ownerA.body.token, body: {} })
  const invB3 = await api('/v1/members/invites', { method: 'POST', token: ownerB.body.token, body: {} })
  const [fA, fB] = await Promise.all([
    api(`/v1/households/invites/${invA3.body.code}/accept`, { method: 'POST', token: guestF.body.token, body: {} }),
    api(`/v1/households/invites/${invB3.body.code}/accept`, { method: 'POST', token: guestF.body.token, body: {} })
  ])
  eq([fA.status, fB.status], [200, 200], '7.1 同一人并发用两个码入两户，两个都 200')
  ok(fA.body?.joined === true && fB.body?.joined === true, '7.2 两个身份都是新加入（joined=true）')
  const fMine = await api('/v1/households/mine', { token: guestF.body.token })
  eq(fMine.body.households.length, 3, '7.3 F 并发后恰有 3 个活跃户（自有 + A + B，无重复行）')
  const fInA = (await api('/v1/members', { token: ownerA.body.token })).body.members.filter((m) => m.user_id === guestF.body.user_id)
  const fInB = (await api('/v1/members', { token: ownerB.body.token })).body.members.filter((m) => m.user_id === guestF.body.user_id)
  eq([fInA.length, fInB.length], [1, 1], '7.4 F 在 A/B 各恰有 1 行成员关系（无重复）')

  // 7b 两人并发消费同一码
  const invA4 = await api('/v1/members/invites', { method: 'POST', token: ownerA.body.token, body: {} })
  const h1 = await login('mh-h1-race')
  const h2 = await login('mh-h2-race')
  const aCountBefore = (await api('/v1/members', { token: ownerA.body.token })).body.member_count
  const [r1, r2] = await Promise.all([
    api(`/v1/households/invites/${invA4.body.code}/accept`, { method: 'POST', token: h1.body.token, body: {} }),
    api(`/v1/households/invites/${invA4.body.code}/accept`, { method: 'POST', token: h2.body.token, body: {} })
  ])
  const statuses = [r1.status, r2.status].sort()
  eq(statuses, [200, 409], '7.5 两人抢同一码：恰一个 200、一个 409')
  const winner = r1.status === 200 ? r1 : r2
  const loser = r1.status === 200 ? r2 : r1
  eq(winner.body.joined, true, '7.6 胜者 joined=true')
  eq({ s: loser.status, c: loser.body?.code }, { s: 409, c: 'INVITE_USED' }, '7.7 败者 409 INVITE_USED')
  const aCountAfter = (await api('/v1/members', { token: ownerA.body.token })).body.member_count
  eq(aCountAfter, aCountBefore + 1, '7.8 A 户只增 1 人（码没被双消费）')

  // 7c 切户与在途上传并发
  const inflight = await newTicket(TCA, 'C-inflight-upload')
  eq(inflight.status, 201, '7.9 C@A 发起一张在途上传票 201')
  const inflightAsset = inflight.body.asset_id
  const [swConcurrent, ticketConcurrent] = await Promise.all([
    api('/v1/households/switch', { method: 'POST', token: TCA, body: { target_household_id: hh.B } }),
    newTicket(TCA, 'C-concurrent-second-ticket')
  ])
  eq(swConcurrent.status, 200, '7.10 切户与在途上传并发：切户 200')
  eq(ticketConcurrent.status, 201, '7.11 并发上传票 201（未 500）')
  const newToken = swConcurrent.body.token
  eq(claims(newToken).hh, hh.B, '7.12 新 token 指向 B')
  // 在途上传仍留在发起它的户（A）—— 旧 token 的 hh 才是归属判据
  ok((await assetIds(TCA)).includes(inflightAsset), '7.13 在途上传仍留在 A 户（发起时的 hh）')
  ok(!(await assetIds(newToken)).includes(inflightAsset), '7.14 切到 B 后看不到 A 户在途资产（0 串户）')
  // 用 B 的 token 去 confirm A 户的 upload_id → 必须 404（没有"切户后写进另一户"的通道）
  const confirmCross = await api(`/v1/assets/${inflightAsset}/confirm`, {
    method: 'POST',
    token: newToken,
    body: { upload_id: inflight.body.upload_id, etags: { L0: '', L1: '', L2: '' } }
  })
  eq({ s: confirmCross.status, c: confirmCross.body?.code }, { s: 404, c: 'UPLOAD_NOT_FOUND' }, '7.15 B token 确认 A 户在途上传 → 404 UPLOAD_NOT_FOUND（跨户写路径不存在）')
  const confirmOwn = await api(`/v1/assets/${inflightAsset}/confirm`, {
    method: 'POST',
    token: TCA,
    body: { upload_id: inflight.body.upload_id, etags: { L0: '', L1: '', L2: '' } }
  })
  ok(confirmOwn.status !== 500, '7.16 旧 token 确认自己的在途上传不 500', confirmOwn.status)
  // 新 token 在 B 户发起的票一定落在 B
  const bTicketNew = await newTicket(newToken, 'B-ticket-from-new-token')
  eq(bTicketNew.status, 201, '7.17 新 token 在 B 户发上传票 201')
  ok(!(await assetIds(ownerA.body.token)).includes(bTicketNew.body.asset_id), '7.18 新 token 发的票没有落进 A 户')

  /* ====================================================== §8 mine 元数据 */
  console.log('\n§8 GET /v1/households/mine 只回元数据')
  const mineC = await api('/v1/households/mine', { token: TCA })
  const ALLOWED = ['household_id', 'name', 'role', 'joined_at', 'member_count', 'device_count', 'device_names', 'is_current']
  const badKeys = []
  for (const h of mineC.body.households) {
    for (const k of Object.keys(h)) if (!ALLOWED.includes(k)) badKeys.push(k)
  }
  eq(badKeys, [], '8.1 每项字段集合 == 白名单（无资产内容 / 设备 SN / 凭据）')
  const raw = JSON.stringify(mineC.body)
  const leakedSecrets = ['MH-ISO-A-SN', 'MH-ISO-B-SN', 'MH-ISO-C-SN', ...Object.values(assetsByHh).flat(), 'secret']
  const hits = leakedSecrets.filter((s) => raw.includes(s))
  eq(hits, [], '8.2 响应体里没有任何他户资产 id / 设备 SN / secret')
  ok(
    mineC.body.households.every(
      (h) => Number.isInteger(h.member_count) && Number.isInteger(h.device_count) && Array.isArray(h.device_names)
    ),
    '8.3 只给计数与设备名（元数据）'
  )
  eq(mineC.body.households.length, 3, '8.4 mine 按 user 返回全部活跃户（不按 token.hh 过滤）')
  const mineA = await api('/v1/households/mine', { token: ownerA.body.token })
  eq(mineA.body.households.map((h) => h.household_id), [hh.A], '8.5 owner A 只看到自己的 1 个户')
  eq(mineA.body.needs_selection, false, '8.6 单户 needs_selection=false')
}

let exitCode = 1
try {
  await waitReady()
  await run()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('qa-multi-household-isolation 崩溃：', err)
  console.error(log.slice(-3000))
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
