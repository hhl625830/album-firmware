/**
 * dedup-e2e.mjs — T05 感知哈希候选组端到端门禁（G01 / G05 / G07）。
 *
 * 真起 backend（pglite 文件库 + local 存储），走 HTTP 上传带 perceptual_hash 的资产，
 * 验证：同户候选组、跨户零暴露、不自动删除、保留建议/可回收空间、用户确认删除后
 * tombstone + purge_receipt + 检索即时不命中。阈值当前是未标定初值，测试只验证
 * 阈值行为正确，不把初值伪装成真实照片评测结论（G07 仍待真实样本标定）。
 */
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import { spawn } from 'node:child_process'
import { createHash } from 'node:crypto'
import { createRequire } from 'node:module'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const require = createRequire(import.meta.url)
const ROOT = path.resolve(import.meta.dirname, '..')
const PORT = Number(process.env.DEDUP_E2E_PORT || 8800 + (process.pid % 700))
const BASE = `http://127.0.0.1:${PORT}`
const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-dedup-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-dedup-obj-'))

const S = { server: null, log: '', hhA: '', hhB: '', tokenA: '', tokenB: '', ids: {} }
const H0 = '0000000000000000'
const H1 = '0000000000000001'
const H64 = 'ffffffffffffffff'

function baseEnv() {
  return {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: DB_DIR,
    STORAGE_DRIVER: 'local',
    STORAGE_DIR: OBJ_DIR,
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'dedup-e2e-secret',
    STORAGE_SECRET: 'dedup-e2e-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    INDEX_MODE: 'mock',
    ASR_MODE: 'mock',
    SEARCH_ENGINE: 'mock-lexical',
    LABEL_ENABLED: 'false',
    AI_SERVICE_URL: 'http://127.0.0.1:9',
    NODE_ENV: 'test'
  }
}

async function waitReady(timeoutMs = 20000) {
  const deadline = Date.now() + timeoutMs
  while (Date.now() < deadline) {
    try {
      const r = await fetch(BASE + '/healthz')
      if (r.ok) return await r.json()
    } catch { /* 还没起来 */ }
    await new Promise((r) => setTimeout(r, 150))
  }
  throw new Error('服务未在 20s 内就绪\n' + S.log)
}

async function startServer() {
  S.server = spawn(process.execPath, ['dist/main.js'], { cwd: ROOT, env: baseEnv(), stdio: ['ignore', 'pipe', 'pipe'] })
  S.server.stdout.on('data', (d) => (S.log += d.toString()))
  S.server.stderr.on('data', (d) => (S.log += d.toString()))
  await waitReady()
}

async function stopServer() {
  if (!S.server) return
  const child = S.server
  S.server = null
  child.kill('SIGKILL')
  await new Promise((resolve) => child.once('exit', resolve))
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
  try { body = text ? JSON.parse(text) : null } catch { body = { raw: text } }
  return { status: res.status, body }
}

function fakeImage(seed, size) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i += 1) buf[i] = h[i % h.length] ^ i
  return buf
}

async function login(code) {
  const res = await api('/v1/auth/wechat/login', { method: 'POST', body: { code } })
  assert.ok([200, 201].includes(res.status), `登录失败 ${res.status}: ${JSON.stringify(res.body)}`)
  return { hh: res.body.household_id, token: res.body.token }
}

async function uploadAsset(token, tag, phash, sizes = [1024, 800, 320]) {
  const layers = [
    { layer: 'L0', width: 1024, height: 768 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
  const bytes = [fakeImage(tag + 'L0', sizes[0]), fakeImage(tag + 'L1', sizes[1]), fakeImage(tag + 'L2', sizes[2])]
  const ticket = await api('/v1/uploads/tickets', {
    method: 'POST',
    token,
    body: {
      filename: `${tag}.jpg`,
      content_sha256: createHash('sha256').update(tag).digest('hex'),
      bytes: bytes.reduce((n, b) => n + b.length, 0),
      media_type: 'image/jpeg',
      ...(phash ? { perceptual_hash: phash } : {}),
      layers
    }
  })
  assert.ok([200, 201].includes(ticket.status), `票据失败 ${tag}: ${JSON.stringify(ticket.body)}`)
  const etags = {}
  for (const put of ticket.body.puts) {
    const idx = ['L0', 'L1', 'L2'].indexOf(put.layer)
    const r = await fetch(put.url, { method: 'PUT', headers: put.headers || {}, body: bytes[idx] })
    assert.equal(r.status, 200, `PUT 失败 ${tag}/${put.layer}`)
    etags[put.layer] = r.headers.get('etag')
  }
  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, {
    method: 'POST', token, body: { upload_id: ticket.body.upload_id, etags }
  })
  assert.ok([200, 201].includes(confirm.status), `confirm 失败 ${tag}: ${JSON.stringify(confirm.body)}`)
  return ticket.body.asset_id
}

async function candidates(token) {
  const r = await api('/v1/assets/duplicate-candidates', { token })
  assert.equal(r.status, 200, `候选组查询失败：${JSON.stringify(r.body)}`)
  return r.body
}

async function recentIds(token) {
  const r = await api('/v1/albums/recent_upload/items?limit=50', { token })
  assert.equal(r.status, 200, `recent_upload 查询失败：${JSON.stringify(r.body)}`)
  return r.body.items.map((i) => i.asset_id)
}

before(async () => {
  await startServer()
  const a = await login('dedup-e2e-A')
  const b = await login('dedup-e2e-B')
  S.hhA = a.hh; S.tokenA = a.token
  S.hhB = b.hh; S.tokenB = b.token
  S.ids.a1 = await uploadAsset(S.tokenA, 'a1-big', H0, [3000, 2000, 1000])
  S.ids.a2 = await uploadAsset(S.tokenA, 'a2-small', H1, [1000, 800, 320])
  S.ids.a3 = await uploadAsset(S.tokenA, 'a3-far', H64, [1000, 800, 320])
  S.ids.a4 = await uploadAsset(S.tokenA, 'a4-no-phash', null, [1000, 800, 320])
  S.ids.b1 = await uploadAsset(S.tokenB, 'b1-other-house', H0, [1000, 800, 320])
})

after(async () => {
  await stopServer()
  fs.rmSync(DB_DIR, { recursive: true, force: true })
  fs.rmSync(OBJ_DIR, { recursive: true, force: true })
})

test('同户近似重复产候选组；跨户同哈希零暴露', async () => {
  const r = await candidates(S.tokenA)
  assert.equal(r.threshold, 8)
  assert.equal(r.groups.length, 1)
  const g = r.groups[0]
  assert.deepEqual(g.asset_ids, [S.ids.a1, S.ids.a2].sort())
  assert.equal(g.reason, 'perceptual_hash')
  assert.equal(g.max_distance, 1)
  assert.ok(!g.asset_ids.includes(S.ids.b1), 'B 户资产绝不能出现在 A 户候选组')
})

test('距离大于阈值不成组；perceptual_hash 为空的存量资产不参与', async () => {
  const r = await candidates(S.tokenA)
  const ids = r.groups.flatMap((g) => g.asset_ids)
  assert.ok(!ids.includes(S.ids.a3), '与 H0 距离 64 的资产不能误入组')
  assert.ok(!ids.includes(S.ids.a4), '缺 perceptual_hash 的资产不参与分组')
})

test('keep_advice 与 reclaimable_bytes 确定性正确，只建议不删除', async () => {
  const r = await candidates(S.tokenA)
  const g = r.groups[0]
  assert.equal(g.keep_advice[0], S.ids.a1, '字节数更大的 a1 应被建议保留')
  assert.equal(g.reclaimable_bytes, 1000 + 800 + 320, '可回收空间只统计建议保留项之外')
  const ids = await recentIds(S.tokenA)
  assert.ok(ids.includes(S.ids.a1) && ids.includes(S.ids.a2), '查询候选组绝不能自动删除资产')
})

test('用户确认删除：purge_receipt + 候选组消失 + 检索即时不命中', async () => {
  const del = await api(`/v1/assets/${S.ids.a2}`, { method: 'DELETE', token: S.tokenA })
  assert.equal(del.status, 200, `删除失败：${JSON.stringify(del.body)}`)
  assert.equal(del.body.deleted, true)
  assert.ok(del.body.purged >= 3, '三层对象应被物理清除')
  assert.deepEqual(del.body.purge_receipt, {
    asset_id: S.ids.a2,
    tombstoned: true,
    objects_removed: del.body.purged,
    objects_failed: 0
  })
  const r = await candidates(S.tokenA)
  assert.equal(r.groups.length, 0, '删除后不再有成组候选')
  const ids = await recentIds(S.tokenA)
  assert.ok(!ids.includes(S.ids.a2), '软删后列表检索必须即时不命中')
})

test('字节完全相同的重传不产第二份资产（E04 回归）', async () => {
  // 同一 content_sha256 再走一次票据：既有完全重复去重必须仍然生效。
  const tag = 'a1-big'
  const layers = [
    { layer: 'L0', width: 1024, height: 768 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
  const ticket = await api('/v1/uploads/tickets', {
    method: 'POST', token: S.tokenA,
    body: {
      filename: `${tag}.jpg`,
      content_sha256: createHash('sha256').update(tag).digest('hex'),
      bytes: 6000, media_type: 'image/jpeg', perceptual_hash: H0, layers
    }
  })
  assert.ok([200, 201].includes(ticket.status))
  assert.equal(ticket.body.asset_id, S.ids.a1, '完全重复必须回到原 asset_id')
  assert.equal(ticket.body.deduped, true, '必须标记 deduped，不能再产生第二份资产')
})
