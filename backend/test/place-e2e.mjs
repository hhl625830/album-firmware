/**
 * place-e2e.mjs — V1.6 粗地名 + 时间/地点检索端到端
 *
 * 真起 backend（pglite + local），验证：
 *   ticket 带 place → 落库 → 列表可读 → 搜「杭州 2024年5月」/「去年夏天 杭州」命中正确资产；
 *   place 带坐标 → 400；跨户搜「杭州」= 0；关闭地点索引 → 清空地名。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const ROOT = path.resolve(import.meta.dirname, '..')
const PORT = Number(process.env.PLACE_E2E_PORT || 8135)
const BASE = `http://127.0.0.1:${PORT}`
const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-place-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-place-obj-'))
let server = null
let log = ''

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

function fakeImage(seed, size = 512) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i++) buf[i] = h[i % h.length] ^ i
  return buf
}

async function login(code) {
  const res = await api('/v1/auth/wechat/login', { method: 'POST', body: { code } })
  assert.ok([200, 201].includes(res.status), JSON.stringify(res.body))
  return { hh: res.body.household_id, token: res.body.token }
}

async function upload(token, tag, capturedAt, placeObj, ticketPlace) {
  const layers = [
    { layer: 'L0', width: 1024, height: 768 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
  const bytes = [fakeImage(tag + 'L0'), fakeImage(tag + 'L1', 400), fakeImage(tag + 'L2', 200)]
  const sha = createHash('sha256').update(tag + '-sha').digest('hex')
  const body = {
    filename: `${tag}.jpg`,
    content_sha256: sha,
    bytes: bytes.reduce((n, b) => n + b.length, 0),
    captured_at: capturedAt,
    layers
  }
  if (ticketPlace !== undefined) body.place = ticketPlace
  else if (placeObj) body.place = placeObj

  const ticket = await api('/v1/uploads/tickets', { method: 'POST', token, body })
  assert.ok([200, 201].includes(ticket.status), `ticket ${tag}: ${JSON.stringify(ticket.body)}`)
  if (!ticket.body.puts || ticket.body.puts.length === 0) return { assetId: ticket.body.asset_id, deduped: true }

  const etags = {}
  for (const put of ticket.body.puts) {
    const idx = ['L0', 'L1', 'L2'].indexOf(put.layer)
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers || {}, body: bytes[idx] })
    assert.equal(res.status, 200, `PUT ${tag}/${put.layer}`)
    etags[put.layer] = res.headers.get('etag')
  }
  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: ticket.body.upload_id, etags }
  })
  assert.ok([200, 201].includes(confirm.status), `confirm ${tag}: ${JSON.stringify(confirm.body)}`)
  return { assetId: ticket.body.asset_id }
}

async function query(token, text) {
  const res = await api('/v1/dialog/query', { method: 'POST', token, body: { text, top_k: 5 } })
  assert.ok([200, 201].includes(res.status), JSON.stringify(res.body))
  return res.body
}

async function waitReady() {
  const deadline = Date.now() + 20000
  while (Date.now() < deadline) {
    try {
      const r = await fetch(BASE + '/healthz')
      if (r.ok) return
    } catch {
      /* not ready */
    }
    await new Promise((r) => setTimeout(r, 150))
  }
  throw new Error('服务未就绪\n' + log)
}

test('V1.6 粗地名与时间检索端到端', async (t) => {
  server = spawn(process.execPath, ['dist/main.js'], {
    cwd: ROOT,
    env: {
      ...process.env,
      PORT: String(PORT),
      DB_DRIVER: 'pglite',
      PGLITE_PATH: DB_DIR,
      STORAGE_DRIVER: 'local',
      STORAGE_DIR: OBJ_DIR,
      PUBLIC_BASE: BASE,
      JWT_SECRET: 'place-e2e-secret',
      STORAGE_SECRET: 'place-e2e-secret',
      WECHAT_MOCK: 'true',
      AUTO_MIGRATE: 'true',
      INDEX_MODE: 'mock',
      ASR_MODE: 'mock',
      SEARCH_ENGINE: 'mock-lexical',
      GEO_PROVIDER: 'mock',
      NODE_ENV: 'test'
    },
    stdio: ['ignore', 'pipe', 'pipe']
  })
  server.stdout.on('data', (d) => (log += d.toString()))
  server.stderr.on('data', (d) => (log += d.toString()))
  t.after(() => {
    if (server && !server.killed) server.kill('SIGTERM')
  })
  await waitReady()

  const a = await login('place-user-a')
  const b = await login('place-user-b')
  const hz = { name: '杭州市西湖区', city: '杭州市', district: '西湖区' }
  const bj = { name: '北京市朝阳区', city: '北京市', district: '朝阳区' }

  const a2024 = await upload(a.token, 'hz-2024', '2024-05-01T12:00:00Z', hz)
  const a2025 = await upload(a.token, 'hz-2025', '2025-07-15T12:00:00Z', hz)
  const c2024 = await upload(a.token, 'bj-2024', '2024-05-10T12:00:00Z', bj)
  await upload(b.token, 'hz-other-household', '2024-05-01T12:00:00Z', hz)

  const list = await api('/v1/assets?limit=20', { token: a.token })
  assert.equal(list.status, 200)
  const byId = new Map(list.body.items.map((x) => [x.asset_id, x]))
  assert.equal(byId.get(a2024.assetId).place_name, '杭州市西湖区')
  assert.equal(byId.get(c2024.assetId).place_city, '北京市')
  assert.equal(byId.get(a2024.assetId).capture_time, '2024-05-01T12:00:00.000Z')

  const may2024Hz = await query(a.token, '杭州 2024年5月')
  assert.deepEqual(may2024Hz.result.items.map((x) => x.asset_id), [a2024.assetId])
  assert.equal(may2024Hz.parsed.place, '杭州市西湖区')
  assert.ok(Array.isArray(may2024Hz.parsed.time_range))
  assert.equal(may2024Hz.result.items[0].place_name, '杭州市西湖区')

  const lastSummerHz = await query(a.token, '去年夏天 杭州')
  assert.deepEqual(lastSummerHz.result.items.map((x) => x.asset_id), [a2025.assetId])

  const may2024 = await query(a.token, '2024年5月')
  assert.deepEqual(
    new Set(may2024.result.items.map((x) => x.asset_id)),
    new Set([a2024.assetId, c2024.assetId])
  )

  // B 户只有杭州图，没有北京图；用「北京」验证 A 的北京资产不会被 B 召回
  const cross = await query(b.token, '北京 2024年5月')
  assert.equal(cross.result.items.length, 0, '跨户不能召回')

  const badPlace = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: a.token,
    body: {
      content_sha256: 'a'.repeat(64),
      bytes: 10,
      layers: [
        { layer: 'L0', width: 10, height: 10 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ],
      place: { name: '杭州', lat: 30.2, lng: 120.1 }
    }
  })
  assert.equal(badPlace.status, 400)
  assert.equal(badPlace.body.code, 'PLACE_COORDINATES_FORBIDDEN')

  // iOS 兜底：用户整批补录的 manual 地名必须被接受
  const manual = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: a.token,
    body: {
      content_sha256: 'b'.repeat(64),
      bytes: 10,
      layers: [
        { layer: 'L0', width: 10, height: 10 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ],
      place: { name: '杭州市', city: '杭州市', source: 'manual' }
    }
  })
  assert.ok([200, 201].includes(manual.status), JSON.stringify(manual.body))

  const geo = await api('/v1/geo/reverse', {
    method: 'POST',
    token: a.token,
    body: { lat: 30.25, lng: 120.16 }
  })
  assert.equal(geo.status, 201)
  assert.equal(geo.body.city, '杭州市')

  const clear = await api('/v1/geo/places', { method: 'DELETE', token: a.token })
  assert.equal(clear.status, 200)
  assert.ok(clear.body.cleared >= 3)
  const after = await api('/v1/assets?limit=20', { token: a.token })
  assert.ok(after.body.items.every((x) => x.place_name === ''))
})
