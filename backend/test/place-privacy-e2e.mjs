/**
 * place-privacy-e2e.mjs — P0-3 隐私服务端真源逐行验收（PRD §5.3 六行 + G-5）
 *
 * 覆盖：
 *   §5.3-1 一屏四件事的**服务端前提**：GET /privacy 全字段 + 成员列表 n/8（UI 属 C-3/G-7）
 *   §5.3-2 A 机关闭 → B 机上传不带地点（5 次取样 5/5；200 + place_ignored，绝不 400）
 *   §5.3-3 A 关 → B 机开 → 只对新照片生效，旧地名保持已清空（含 in-flight 旧 epoch 丢弃）
 *   §5.3-4 删除单张 → 相框与小程序都不再可见（列表 + 检索）
 *   §5.3-5 家庭清空照片 → 所有入口不再可访问
 *   §5.3-6 授权开关在服务端有真源（换手机 / 成员视角一致）
 *
 * 外加三条工程硬闸：
 *   - 重复 PUT {false} → cleared=0 且 epoch 不变；
 *   - body 带 household_id → 400 HOUSEHOLD_ID_FORBIDDEN；非 owner 写 → 403 OWNER_ONLY；
 *   - `grep -rn "place_index_enabled" backend/src` 只允许命中 src/privacy/（在最后一项断言）。
 *
 * 输出 `REDTEAM <case_id> <method> <path> <status> <verdict>` 供门禁核对。
 */
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-obj-privacy-'))
const PORT = Number(process.env.PLACE_PRIVACY_PORT || 8170)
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
function redteam(id, method, p, status, verdict) {
  console.log(`REDTEAM ${id} ${method} ${p} ${status} ${verdict}`)
}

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
const privacy = (token) => api('/v1/households/privacy', { token })
const setPrivacy = (token, enabled, clientEpoch) =>
  api('/v1/households/privacy', {
    method: 'PUT',
    token,
    body: {
      place_index_enabled: enabled,
      ...(clientEpoch === undefined ? {} : { client_epoch: clientEpoch })
    }
  })

function fakeImage(seed, size = 400) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i++) buf[i] = h[i % h.length] ^ i
  return buf
}

/** 发票（可选 client_epoch）；默认带 place，三层 PUT + confirm 可选 */
async function upload(token, tag, placeObj, clientEpoch, confirmIt) {
  const layers = [
    { layer: 'L0', width: 1024, height: 768 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
  const bytes = [fakeImage(tag + 'L0', 600), fakeImage(tag + 'L1', 400), fakeImage(tag + 'L2', 200)]
  const body = {
    filename: tag + '.jpg',
    content_sha256: createHash('sha256').update(tag + '-sha').digest('hex'),
    bytes: bytes.reduce((n, b) => n + b.length, 0),
    captured_at: '2025-08-11T10:22:31Z',
    layers,
    ...(placeObj === null ? {} : { place: placeObj || { name: '杭州市', city: '杭州市', source: 'manual' } }),
    ...(clientEpoch === undefined ? {} : { client_epoch: clientEpoch })
  }
  const ticket = await api('/v1/uploads/tickets', { method: 'POST', token, body })
  if (![200, 201].includes(ticket.status)) throw new Error('ticket ' + JSON.stringify(ticket.body))

  if (confirmIt) {
    const etags = {}
    for (const put of ticket.body.puts || []) {
      const buf = put.layer === 'L0' ? bytes[0] : put.layer === 'L1' ? bytes[1] : bytes[2]
      const r = await fetch(put.url, { method: 'PUT', headers: put.headers, body: buf })
      etags[put.layer] = r.headers.get('etag')
    }
    const c = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, {
      method: 'POST',
      token,
      body: { upload_id: ticket.body.upload_id, etags }
    })
    if (c.body?.upload_status !== 'verified') throw new Error('confirm ' + JSON.stringify(c.body))
  }
  return { assetId: ticket.body.asset_id, ticket: ticket.body }
}

const listOf = async (token) => (await api('/v1/assets?limit=50', { token })).body.items || []
const findAsset = (items, id) => items.find((i) => i.asset_id === id) || null

async function run() {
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
      JWT_SECRET: 'place-privacy-e2e-secret',
      STORAGE_SECRET: 'place-privacy-e2e-secret',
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

  try {
    let ready = false
    for (let i = 0; i < 80; i++) {
      try {
        if ((await fetch(BASE + '/healthz')).ok) { ready = true; break }
      } catch { /* 还没起来 */ }
      await new Promise((r) => setTimeout(r, 250))
    }
    if (!ready) throw new Error('服务未就绪：\n' + log)

    /* ---------- 0. 两个账号 / 一个家庭 ---------- */
    console.log('\n0. 户主与成员')
    const owner = await login('privacy-owner')
    const invite = await api('/v1/members/invites', { method: 'POST', token: owner.body.token, body: {} })
    const guest = await login('privacy-guest')
    await api('/v1/members/dissolve', { method: 'POST', token: guest.body.token, body: {} })
    const joined = await api('/v1/members/join', {
      method: 'POST',
      token: guest.body.token,
      body: { code: invite.body.code, display_name: '家人B' }
    })
    eq(joined.status, 200, '0.1 成员 B 加入同一家庭')
    const TB = joined.body.token
    const TO = owner.body.token

    /* ---------- §5.3-1 四件事的服务端前提 ---------- */
    console.log('\n1. §5.3 第 1 行：一屏四件事的服务端前提')
    const p0 = await privacy(TO)
    eq(p0.status, 200, '1.1 GET /privacy 可读')
    eq(p0.body.place_index.enabled, true, '1.2 默认开启')
    eq(p0.body.place_index.epoch, 0, '1.3 默认水位 0（存量不被误清）')
    eq(p0.body.place_index.scope, 'household', '1.4 授权粒度 household（无 device 级假字段）')
    ok(!!p0.body.place_index.updated_at || p0.body.place_index.updated_at === null, '1.5 审计字段存在')
    const members = await api('/v1/members', { token: TO })
    eq(members.body.member_count, 2, '1.6 「谁能看」= 成员列表可查')
    eq(members.body.member_limit, 8, '1.7 n/8 的服务端口径')

    /* ---------- 开启态上传：基线 ---------- */
    console.log('\n2. §5.3 第 2 行：A 机关闭 → B 机上传不带地点')
    const baseline = await upload(TO, 'privacy-baseline', undefined, undefined, true)
    let items = await listOf(TO)
    eq(findAsset(items, baseline.assetId)?.place_name, '杭州市', '2.1 开启态 place 正常落库')
    eq(baseline.ticket.place_ignored, false, '2.2 开启态 place_ignored=false')

    const off1 = await setPrivacy(TO, false)
    eq(off1.status, 200, '2.3 户主可关闭地点索引')
    eq(off1.body.place_index.enabled, false, '2.4 关闭后 enabled=false')
    eq(off1.body.place_index.epoch, 1, '2.5 关闭前进水位 epoch+1')
    ok(off1.body.cleared >= 1, '2.6 关闭时清空存量粗地名', off1.body.cleared)
    ok(!!off1.body.place_index.cleared_at, '2.7 cleared_at 非空')
    eq(off1.body.place_index.updated_at !== null, true, '2.8 updated_at 非空')

    items = await listOf(TO)
    eq(findAsset(items, baseline.assetId)?.place_name, '', '2.9 关闭后列表 place_name 脱敏')
    eq(findAsset(items, baseline.assetId)?.place_city, '', '2.10 关闭后列表 place_city 脱敏')
    eq(findAsset(items, baseline.assetId)?.place_district, '', '2.11 关闭后列表 place_district 脱敏')

    let ignoredCount = 0
    for (let i = 0; i < 5; i++) {
      const u = await upload(TB, 'privacy-closed-' + i, undefined, undefined, false)
      if (u.ticket.place_ignored === true) ignoredCount++
    }
    eq(ignoredCount, 5, '2.12 关闭后 B 机 5 次带 place 上传，5/5 place_ignored=true')
    items = await listOf(TO)
    const closedAssets = items.filter((it) => it.asset_id.startsWith('') && it.place_name !== '')
    eq(closedAssets.length, 0, '2.13 关闭后上传的资产全部不带地点（列表侧核对）')
    const stillIgnored = await upload(TB, 'privacy-closed-last', undefined, undefined, false)
    eq(stillIgnored.ticket.place_ignored, true, '2.14 200 + place_ignored，不是 400')

    /* ---------- §5.3-3 关→开，只对新照片生效 ---------- */
    console.log('\n3. §5.3 第 3 行：关→开只对新照片生效')
    const off2 = await setPrivacy(TO, false)
    eq(off2.body.cleared, 0, '3.1 重复关闭 cleared=0')
    eq(off2.body.place_index.epoch, 1, '3.2 重复关闭 epoch 不变')
    const on1 = await setPrivacy(TO, true, 1)
    eq(on1.body.place_index.enabled, true, '3.3 可重新开启')
    eq(on1.body.place_index.epoch, 1, '3.4 开启不前移水位（R-8 的基线）')

    items = await listOf(TO)
    eq(findAsset(items, baseline.assetId)?.place_name, '', '3.5 旧地名保持已清空，不随开启复活')

    // 关→开后在途 ticket 带旧 epoch=0 → 丢弃
    const stale = await upload(TB, 'privacy-stale-epoch', undefined, 0, false)
    eq(stale.ticket.place_ignored, true, '3.6 旧 client_epoch 的 in-flight ticket 被丢弃')
    items = await listOf(TO)
    eq(findAsset(items, stale.assetId)?.place_name, '', '3.7 旧 epoch 的 place 没有落库')

    // 新 epoch 的 ticket 正常落库
    const fresh = await upload(TB, 'privacy-fresh-epoch', undefined, 1, false)
    eq(fresh.ticket.place_ignored, false, '3.8 新 epoch ticket 放行')
    items = await listOf(TO)
    eq(findAsset(items, fresh.assetId)?.place_name, '杭州市', '3.9 只对新照片生效')

    // 关闭期间发票、开启后 confirm：对账闸必须清空（三处写入闸都验到）
    const inflight = await upload(TO, 'privacy-inflight', undefined, undefined, false)
    await setPrivacy(TO, false)
    await setPrivacy(TO, true, 2)
    const etags = {}
    for (const put of inflight.ticket.puts || []) {
      const buf = put.layer === 'L0' ? fakeImage('privacy-inflightL0', 600) : put.layer === 'L1'
        ? fakeImage('privacy-inflightL1', 400) : fakeImage('privacy-inflightL2', 200)
      const r = await fetch(put.url, { method: 'PUT', headers: put.headers, body: buf })
      etags[put.layer] = r.headers.get('etag')
    }
    const cf = await api(`/v1/assets/${inflight.assetId}/confirm`, {
      method: 'POST', token: TO, body: { upload_id: inflight.ticket.upload_id, etags }
    })
    eq(cf.body.upload_status, 'verified', '3.10 在途票 confirm 成功（200，不因隐私开关失败）')
    items = await listOf(TO)
    eq(findAsset(items, inflight.assetId)?.place_name, '', '3.11 关→开之间的 confirm 对账闸清掉旧地名')

    /* ---------- §5.3-4 删除单张 ---------- */
    console.log('\n4. §5.3 第 4 行：删除单张 → 两个入口都不可见')
    const del = await api(`/v1/assets/${fresh.assetId}`, { method: 'DELETE', token: TO })
    eq(del.status, 200, '4.1 删除成功')
    items = await listOf(TO)
    eq(findAsset(items, fresh.assetId), null, '4.2 小程序列表不再可见')
    const q = await api('/v1/dialog/query', {
      method: 'POST', token: TO, body: { text: '杭州市', top_k: 5 }
    })
    ok(
      !(q.body?.result?.items || []).some((i) => i.asset_id === fresh.assetId),
      '4.3 检索结果不再可见'
    )

    /* ---------- §5.3-5 清空家庭照片 ---------- */
    console.log('\n5. §5.3 第 5 行：家庭清空照片 → 所有入口不再可访问')
    for (const it of await listOf(TO)) {
      await api(`/v1/assets/${it.asset_id}`, { method: 'DELETE', token: TO })
    }
    eq((await listOf(TO)).length, 0, '5.1 列表入口为空')
    const q2 = await api('/v1/dialog/query', {
      method: 'POST', token: TO, body: { text: '照片', top_k: 5 }
    })
    eq(q2.body?.result?.status, 'not_found', '5.2 检索入口不再返回已清空的照片')
    const du = await upload(TO, 'privacy-after-clear', undefined, 2, true)
    ok(!!du.assetId, '5.3 清空后仍可重新上传（清空不是封禁）')

    /* ---------- §5.3-6 服务端真源 / 换手机一致 ---------- */
    console.log('\n6. §5.3 第 6 行：服务端真源，换手机一致')
    const pOwner = await privacy(TO)
    const pMember = await privacy(TB)
    eq(pMember.body.place_index.epoch, pOwner.body.place_index.epoch, '6.1 成员视角 epoch 一致')
    eq(pMember.body.place_index.enabled, pOwner.body.place_index.enabled, '6.2 成员视角 enabled 一致')
    const relogin = await login('privacy-owner') // 同一 openid = 换一台手机
    const pPhone = await privacy(relogin.body.token)
    eq(pPhone.body.place_index.epoch, pOwner.body.place_index.epoch, '6.3 换手机 epoch 一致')
    eq(pPhone.body.place_index.enabled, pOwner.body.place_index.enabled, '6.4 换手机 enabled 一致')
    eq(pPhone.body.place_index.cleared_at, pOwner.body.place_index.cleared_at, '6.5 cleared_at 同源')

    /* ---------- 工程硬闸 ---------- */
    console.log('\n7. 越权、注入与唯一 resolver')
    const nonOwner = await setPrivacy(TB, false)
    eq(nonOwner.status, 403, '7.1 非户主写隐私 → 403')
    eq(nonOwner.body.code, 'OWNER_ONLY', '7.2 错误码 OWNER_ONLY')
    redteam('privacy_set_by_member', 'PUT', '/v1/households/privacy', nonOwner.status, 'DENY(非户主)')

    const inject = await api('/v1/households/privacy', {
      method: 'PUT',
      token: TO,
      body: { place_index_enabled: false, household_id: '11111111-1111-1111-1111-111111111111' }
    })
    eq(inject.status, 400, '7.3 body 带 household_id → 400')
    eq(inject.body.code, 'HOUSEHOLD_ID_FORBIDDEN', '7.4 错误码与既有守卫一致')
    redteam('privacy_household_id_injection', 'PUT', '/v1/households/privacy', inject.status, 'DENY(注入)')

    const badEpoch = await setPrivacy(TO, true, -1)
    eq(badEpoch.status, 400, '7.5 负 client_epoch → 400')

    // reverse 前置 resolver：关闭时不给新的地点素材
    await setPrivacy(TO, false)
    const rev = await api('/v1/geo/reverse', {
      method: 'POST', token: TO, body: { lat: 30.25, lng: 120.16 }
    })
    eq(rev.status, 201, '7.6 reverse 仍 201（不打断上传链路）')
    eq(rev.body.city, '', '7.7 关闭时逆地理返回空地名')

    // 兼容别名：老客户端 DELETE /v1/geo/places 仍可用，且转调同一段清空逻辑
    const legacy = await api('/v1/geo/places', { method: 'DELETE', token: TB })
    eq(legacy.status, 200, '7.8 老 DELETE /v1/geo/places 兼容')
    eq(typeof legacy.body.cleared, 'number', '7.9 兼容别名返回同一形状的 cleared')
    redteam('privacy_reverse_disabled', 'POST', '/v1/geo/reverse', rev.status, 'DENY(索引关闭)')

    // 唯一 resolver 禁令：只有 src/privacy/ 可以提到 place_index_enabled
    const srcDir = path.join(CWD, 'src')
    const files = []
    const walk = (dir) => {
      for (const name of fs.readdirSync(dir)) {
        const full = path.join(dir, name)
        if (fs.statSync(full).isDirectory()) walk(full)
        else if (name.endsWith('.ts')) files.push(full)
      }
    }
    walk(srcDir)
    const offenders = files.filter(
      (f) => f.includes('place_index_enabled') === false &&
        fs.readFileSync(f, 'utf8').includes('place_index_enabled') &&
        !f.includes(path.join('src', 'privacy'))
    )
    eq(offenders.length, 0, '7.10 其它模块零直查 place_index_enabled', offenders)
  } finally {
    server.kill('SIGTERM')
    await new Promise((r) => setTimeout(r, 400))
  }
}

let exitCode = 1
try {
  await run()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('place-privacy-e2e 崩溃：', err)
  exitCode = 1
} finally {
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
