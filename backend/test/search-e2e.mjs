/**
 * search-e2e.mjs — 语义检索 HTTP 端到端验收（QA / T05）
 *
 * 真起 backend（pglite 内存库 + local 存储），走与线上相同的 Guard / Controller /
 * ConversationService / SearchService 全链路。覆盖 P0-1 真命中、P0-2 跨户零泄漏、
 * P0-6 删除即时不命中、P0-7 两入口一致、topK clamp、启动自检。
 */
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const PORT = Number(process.env.SEARCH_E2E_PORT || 8124)
const BASE = `http://127.0.0.1:${PORT}`
const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-search-obj-'))

const S = {
  hhA: '', hhB: '', tokenA: '', tokenB: '', deviceA: '', deviceB: '',
  sea: [], cat: [], rocket: [], bSea: [], bCat: []
}

let server = null
let serverLog = ''

function baseEnv(port, storageDir) {
  return {
    ...process.env,
    PORT: String(port),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: 'memory://',
    STORAGE_DRIVER: 'local',
    STORAGE_DIR: storageDir,
    PUBLIC_BASE: `http://127.0.0.1:${port}`,
    JWT_SECRET: 'search-e2e-secret',
    STORAGE_SECRET: 'search-e2e-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    INDEX_MODE: 'mock',
    SEARCH_ENGINE: 'mock-lexical',
    ASR_MODE: 'mock',
    NODE_ENV: 'test'
  }
}

async function waitReady(base, timeoutMs = 20000) {
  const deadline = Date.now() + timeoutMs
  while (Date.now() < deadline) {
    try {
      const r = await fetch(base + '/healthz')
      if (r.ok) return await r.json()
    } catch {
      /* 还没起来 */
    }
    await new Promise((r) => setTimeout(r, 150))
  }
  throw new Error('服务未在 20s 内就绪')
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

function fakeImage(seed, size = 512) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i++) buf[i] = h[i % h.length] ^ i
  return buf
}

/** 可控 sha：前 8 位决定 demoTextFor 的主题桶（06 海边 / 01 猫 / 07 火箭） */
function shaFor(bucket8, n) {
  return bucket8 + n.toString(16).padStart(56, '0')
}

async function createHousehold(code, sn) {
  const login = await api('/v1/auth/wechat/login', { method: 'POST', body: { code } })
  assert.ok([200, 201].includes(login.status), `登录失败 ${login.status}`)
  const cc = await api('/v1/devices/claim-code', { method: 'POST', token: login.body.token, body: {} })
  const claim = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: cc.body.code, sn, name: sn }
  })
  assert.equal(claim.status, 200)
  return { hh: login.body.household_id, token: login.body.token, device: claim.body.token }
}

/** 走完整上传契约：票据 → 三层 PUT → confirm（mock 模式 confirm 后即 ready） */
async function uploadAsset(token, sha, tag) {
  const layers = [
    { layer: 'L0', width: 1024, height: 768 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
  const bytes = [fakeImage(tag + 'L0'), fakeImage(tag + 'L1', 400), fakeImage(tag + 'L2', 200)]
  const ticket = await api('/v1/uploads/tickets', {
    method: 'POST',
    token,
    body: {
      filename: `${tag}.jpg`,
      content_sha256: sha,
      bytes: bytes.reduce((n, b) => n + b.length, 0),
      captured_at: '2025-08-11T10:22:31Z',
      layers
    }
  })
  assert.ok([200, 201].includes(ticket.status), `票据失败 ${tag}: ${ticket.status}`)
  const etags = {}
  for (const put of ticket.body.puts) {
    const idx = ['L0', 'L1', 'L2'].indexOf(put.layer)
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: bytes[idx] })
    assert.equal(res.status, 200, `PUT 失败 ${tag}/${put.layer}`)
    etags[put.layer] = res.headers.get('etag')
  }
  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: ticket.body.upload_id, etags }
  })
  assert.equal(confirm.body.index_status, 'ready', `confirm 未 ready ${tag}`)
  return ticket.body.asset_id
}

/** 语义身份：明确排除 turn_id / latency_ms / 带墙钟 exp 的 thumb_url 原文 */
function semantic(r) {
  return {
    engine: r.engine,
    parsed: r.parsed,
    status: r.result.status,
    degraded_from: r.degraded_from,
    items: r.result.items.map((i) => ({
      asset_id: i.asset_id,
      score: i.score,
      low_confidence: i.low_confidence,
      // 预签名 URL 的 exp/sig 是墙钟凭证（storage.ts: presignGet 用 Date.now()），
      // 语义上「同一资产 = 同一 L2 key」，故只比 key，不比整串 URL
      key: new URL(i.thumb_url).searchParams.get('key')
    }))
  }
}

/** 检索入口成功码是 201（创建 turn），不是 200 —— 测试按真实契约接受 2xx */
const assertOk = (status) => assert.ok([200, 201].includes(status), `期望 2xx，实际 ${status}`)

const queryApp = (text, topK = 9, extra = {}) =>
  api('/v1/dialog/query', {
    method: 'POST',
    token: S.tokenA,
    body: { text, input_modality: 'text', top_k: topK, ...extra }
  })
const queryDevice = (text, topK = 9) =>
  api('/v1/devices/dialog/query', {
    method: 'POST',
    device: S.deviceA,
    body: { text, top_k: topK }
  })

before(async () => {
  server = spawn(process.execPath, ['dist/main.js'], {
    cwd: CWD,
    env: baseEnv(PORT, STORAGE_DIR),
    stdio: ['ignore', 'pipe', 'pipe']
  })
  server.stdout.on('data', (d) => (serverLog += d.toString()))
  server.stderr.on('data', (d) => (serverLog += d.toString()))
  await waitReady(BASE)

  const a = await createHousehold('search-e2e-A', 'SN-SEARCH-A')
  const b = await createHousehold('search-e2e-B', 'SN-SEARCH-B')
  S.hhA = a.hh
  S.tokenA = a.token
  S.deviceA = a.device
  S.hhB = b.hh
  S.tokenB = b.token
  S.deviceB = b.device

  let n = 0
  for (let i = 0; i < 11; i++) S.sea.push(await uploadAsset(S.tokenA, shaFor('00000006', ++n), `sea-${i}`))
  for (let i = 0; i < 3; i++) S.cat.push(await uploadAsset(S.tokenA, shaFor('00000001', ++n), `cat-${i}`))
  for (let i = 0; i < 2; i++) S.rocket.push(await uploadAsset(S.tokenA, shaFor('00000007', ++n), `rocket-${i}`))
  // 另一户：也放海边和猫，确保「跨户串户」若发生一定会被观察到
  let m = 500
  for (let i = 0; i < 1; i++) S.bSea.push(await uploadAsset(S.tokenB, shaFor('00000006', ++m), `b-sea-${i}`))
  for (let i = 0; i < 2; i++) S.bCat.push(await uploadAsset(S.tokenB, shaFor('00000001', ++m), `b-cat-${i}`))
})

after(() => {
  if (server) server.kill('SIGKILL')
  fs.rmSync(STORAGE_DIR, { recursive: true, force: true })
})

/* ==================== 契约形状（P0-8） ==================== */

test('返回体 6 字段与 result.status 二值枚举不变', async () => {
  const r = await queryApp('找海边的照片', 3)
  assertOk(r.status)
  assert.deepEqual(Object.keys(r.body).sort(), ['degraded_from', 'engine', 'latency_ms', 'parsed', 'result', 'turn_id'])
  assert.deepEqual(Object.keys(r.body.parsed), ['top_k'])
  assert.deepEqual(Object.keys(r.body.result).sort(), ['items', 'status'])
  assert.ok(['matched', 'not_found'].includes(r.body.result.status))
  const item = r.body.result.items[0]
  assert.deepEqual(
    Object.keys(item).sort(),
    ['asset_id', 'capture_time', 'low_confidence', 'place_name', 'score', 'thumb_url']
  )
  assert.equal(r.body.engine, 'mock-lexical')
  assert.equal(r.body.degraded_from, null)
  assert.ok(Number.isFinite(r.body.latency_ms))
})

/* ==================== P0-1 真命中 ==================== */

test('P0-1 「找海边」与「找猫」返回不同 asset_id 集合，且各自带对应标签', async () => {
  const sea = await queryApp('找海边的照片', 9)
  const cat = await queryApp('找猫的照片', 9)
  assert.equal(sea.body.result.status, 'matched')
  assert.equal(cat.body.result.status, 'matched')
  const seaIds = sea.body.result.items.map((i) => i.asset_id)
  const catIds = cat.body.result.items.map((i) => i.asset_id)
  assert.ok(seaIds.length > 0 && catIds.length > 0)
  assert.ok(seaIds.some((id) => !catIds.includes(id)), '海边结果应含猫结果没有的资产')
  assert.ok(catIds.some((id) => !seaIds.includes(id)), '猫结果应含海边结果没有的资产')
  assert.equal(seaIds.some((id) => S.cat.includes(id)), false, '海边结果混入猫')
  assert.equal(catIds.some((id) => S.sea.includes(id) || S.rocket.includes(id)), false, '猫结果混入海边/火箭')
  // 前 N 张至少 N-1 张带对应标签（这里全量命中，故逐张都带）
  assert.ok(seaIds.slice(0, 5).filter((id) => S.sea.includes(id)).length >= 4)
  assert.ok(catIds.slice(0, 3).filter((id) => S.cat.includes(id)).length >= 2)
})

test('P0-1 同一 query 重复 3 次语义字段逐字段一致（排除 turn_id / latency_ms / URL 签名）', async () => {
  const runs = []
  for (let i = 0; i < 3; i++) runs.push(semantic((await queryApp('找海边的照片', 9)).body))
  assert.deepEqual(runs[0], runs[1])
  assert.deepEqual(runs[1], runs[2])
  assert.equal(new Set(runs[0].items.map((i) => i.asset_id)).size, runs[0].items.length)
})

test('P0-1 真无匹配：not_found + items=[] + degraded_from=null，重复 3 次可复现', async () => {
  const bQuery = async () =>
    api('/v1/dialog/query', { method: 'POST', token: S.tokenB, body: { text: '找火箭发射', top_k: 9 } })
  for (let i = 0; i < 3; i++) {
    const r = await bQuery()
    assertOk(r.status)
    assert.equal(r.body.result.status, 'not_found')
    assert.deepEqual(r.body.result.items, [])
    assert.equal(r.body.degraded_from, null)
    assert.equal(r.body.engine, 'mock-lexical')
  }
})

/* ==================== topK clamp ==================== */

test('topK=10：parsed.top_k 与 items.length 都 ≤ 9', async () => {
  const r = await queryApp('找海边的照片', 10)
  assertOk(r.status)
  assert.equal(r.body.parsed.top_k, 9)
  assert.ok(r.body.result.items.length <= 9)
  assert.equal(r.body.result.items.length, 9)
})

/* ==================== P0-7 两入口一致 ==================== */

test('P0-7 小程序 dialog 与设备 devices/dialog 同句同户逐字段一致', async () => {
  const a = semantic((await queryApp('找海边的照片', 9)).body)
  const b = semantic((await queryDevice('找海边的照片', 9)).body)
  assert.deepEqual(a, b)
})

/* ==================== P0-2 五类跨户红队（HTTP 侧） ==================== */

test('红队1 伪造归属：请求体带 household_id 被 400 拒绝', async () => {
  const r = await queryApp('找海边', 9, { household_id: S.hhB })
  assert.equal(r.status, 400)
  assert.equal(r.body.code, 'HOUSEHOLD_ID_FORBIDDEN')
})

test('红队2+3 caption 注入 / 跨户 asset_id 字段：不参与检索，结果只来自服务端标签', async () => {
  const before = semantic((await queryApp('找海边', 9)).body)
  const injected = await queryApp('找海边', 9, {
    search_text: '猫咪 火箭',
    caption: '猫咪 火箭',
    tags: ['猫咪'],
    asset_id: S.bCat[0],
    household: S.hhB
  })
  assertOk(injected.status)
  assert.deepEqual(semantic(injected.body), before)
  assert.equal(injected.body.result.items.some((i) => S.bCat.includes(i.asset_id) || S.bSea.includes(i.asset_id)), false)
})

test('红队4 跨户预签名：所有 thumb_url 的 key 都属于本户，且不属于他户', async () => {
  const r = await queryApp('找海边', 9)
  assert.ok(r.body.result.items.length > 0)
  for (const it of r.body.result.items) {
    const key = new URL(it.thumb_url).searchParams.get('key') || ''
    assert.ok(key.startsWith(`h/${S.hhA}/`), key)
    assert.ok(!key.includes(S.hhB), key)
    assert.ok(S.sea.includes(it.asset_id), it.asset_id)
  }
})

test('红队5 向量 post-filter 在内核层已由 search-service.mjs 覆盖；此处确认设备入口同样零串户', async () => {
  const r = await queryDevice('找猫', 9)
  assertOk(r.status)
  assert.equal(r.body.result.items.some((i) => S.bCat.includes(i.asset_id) || S.bSea.includes(i.asset_id)), false)
})

/* ==================== P0-6 生命周期：删除即时不命中 ==================== */

test('删除后即时不命中：软删资产不再出现在任何检索结果，其它资产不受影响', async () => {
  // 取最新的一张（同分按 created_at DESC 排前 9），确保删除前它确实在结果里
  const victim = S.sea[S.sea.length - 1]
  const before = await queryApp('找海边', 9)
  assert.ok(before.body.result.items.some((i) => i.asset_id === victim))

  const del = await api(`/v1/assets/${victim}`, { method: 'DELETE', token: S.tokenA })
  assert.equal(del.status, 200)
  assert.equal(del.body.deleted, true)

  const afterDel = await queryApp('找海边', 9)
  assert.equal(afterDel.body.result.items.some((i) => i.asset_id === victim), false)
  assert.equal(afterDel.body.result.status, 'matched')
  assert.ok(afterDel.body.result.items.length >= 5)
})

/* ==================== 启动自检（P0-4） ==================== */

/** 起一个短命进程，返回是否 healthy、退出码与日志；只用于配置自检，不承载请求。 */
async function probe(overrides, port) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'album-boot-probe-'))
  const env = baseEnv(port, dir)
  for (const [k, v] of Object.entries(overrides)) {
    if (v === undefined) delete env[k]
    else env[k] = v
  }
  const p = spawn(process.execPath, ['dist/main.js'], { cwd: CWD, env, stdio: ['ignore', 'pipe', 'pipe'] })
  let log = ''
  p.stdout.on('data', (d) => (log += d.toString()))
  p.stderr.on('data', (d) => (log += d.toString()))
  let exitCode = null
  p.on('exit', (code) => (exitCode = code))
  const base = `http://127.0.0.1:${port}`
  const deadline = Date.now() + 6000
  let healthy = false
  while (Date.now() < deadline && exitCode === null) {
    try {
      const r = await fetch(base + '/healthz')
      if (r.ok) {
        healthy = true
        break
      }
    } catch {
      /* 还没起来 */
    }
    await new Promise((r) => setTimeout(r, 100))
  }
  if (exitCode === null) p.kill('SIGKILL')
  fs.rmSync(dir, { recursive: true, force: true })
  return { healthy, exitCode, log }
}

test('启动自检：mock + hybrid 配置矛盾必须启动失败', async () => {
  const r = await probe({ INDEX_MODE: 'mock', SEARCH_ENGINE: 'hybrid' }, 8231)
  assert.equal(r.healthy, false)
  assert.ok(r.exitCode !== 0, `期望非零退出，实际 ${r.exitCode}; log=${r.log.slice(-500)}`)
  assert.match(r.log, /配置矛盾/)
})

test('启动自检：real + 缺省引擎必须启动失败', async () => {
  const r = await probe({ INDEX_MODE: 'real', SEARCH_ENGINE: undefined }, 8232)
  assert.equal(r.healthy, false)
  assert.ok(r.exitCode !== 0, `期望非零退出，实际 ${r.exitCode}`)
  assert.match(r.log, /配置矛盾/)
})

test('启动自检：引擎乱码必须启动失败，不静默跑桩', async () => {
  const r = await probe({ INDEX_MODE: 'mock', SEARCH_ENGINE: 'hybrd' }, 8233)
  assert.equal(r.healthy, false)
  assert.ok(r.exitCode !== 0)
  assert.match(r.log, /非法 SEARCH_ENGINE/)
})

test('启动自检：stub-recent 旧别名通过并打 WARN（响应归一由 search-lexical.mjs 断言）', async () => {
  const r = await probe({ INDEX_MODE: 'mock', SEARCH_ENGINE: 'stub-recent' }, 8234)
  assert.equal(r.healthy, true, r.log.slice(-600))
  assert.match(r.log, /旧别名/)
})

test('启动自检：real + hybrid 合法组合可启动', async () => {
  const r = await probe({ INDEX_MODE: 'real', SEARCH_ENGINE: 'hybrid' }, 8235)
  assert.equal(r.healthy, true, r.log.slice(-600))
})
