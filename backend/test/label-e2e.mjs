/**
 * label-e2e.mjs — T03 A07 查询链路端到端门禁（G04 / G06）
 *
 * 真起 backend（pglite 文件库 + local 存储）验证四件事：
 *   1. 既有自动打标词（confirm 的 caption/tags → search_text）能被既有查询命中；
 *   2. 没标注过的词明确「没找到」，不按坐标 / 文件名 / 上传时间猜；
 *   3. 用户手填描述是锁定态，存量 label_assets.mjs 后台补标不覆盖；
 *   4. 检索阶段注入 ai-service 不可达（AI_SERVICE_URL 指向拒绝连接的端口），
 *      找照片仍可用；VLM 只负责入库后的离线打标。
 *
 * 本文件不修改 search/、label/、ai-service/ 任何源码，只调用既有 HTTP 与既有脚本。
 */
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import { spawn, spawnSync } from 'node:child_process'
import { createHash } from 'node:crypto'
import { createRequire } from 'node:module'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const require = createRequire(import.meta.url)
const ROOT = path.resolve(import.meta.dirname, '..')
// pid 派生端口：避免上一轮异常退出留下的进程被误当成新服务
const PORT = Number(process.env.LABEL_E2E_PORT || 7700 + (process.pid % 500))
const BASE = `http://127.0.0.1:${PORT}`
const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-e2e-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-e2e-obj-'))

const S = {
  server: null,
  log: '',
  hhA: '',
  tokenA: '',
  tokenB: '',
  labeled: '',
  plain: '',
  locked: '',
  lockedTicket: null,
  foreign: ''
}

function baseEnv() {
  return {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: DB_DIR,
    STORAGE_DRIVER: 'local',
    STORAGE_DIR: OBJ_DIR,
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'label-e2e-secret',
    STORAGE_SECRET: 'label-e2e-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    INDEX_MODE: 'mock',
    SEARCH_ENGINE: 'mock-lexical',
    ASR_MODE: 'mock',
    // AI 只在入库后离线打标；这里故意让上游不可达，验证检索不依赖它
    LABEL_ENABLED: 'true',
    LABEL_SCAN_MS: '200',
    CAPTION_TIMEOUT_MS: '200',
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
    } catch {
      /* 还没起来 */
    }
    await new Promise((r) => setTimeout(r, 150))
  }
  throw new Error('服务未在 20s 内就绪\n' + S.log)
}

async function startServer() {
  S.server = spawn(process.execPath, ['dist/main.js'], {
    cwd: ROOT,
    env: baseEnv(),
    stdio: ['ignore', 'pipe', 'pipe']
  })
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

function shaFor(bucket8, n) {
  return bucket8 + n.toString(16).padStart(56, '0')
}

async function login(code) {
  const res = await api('/v1/auth/wechat/login', { method: 'POST', body: { code } })
  assert.ok([200, 201].includes(res.status), `登录失败 ${JSON.stringify(res.body)}`)
  return { hh: res.body.household_id, token: res.body.token }
}

async function uploadAsset(token, sha, tag, label) {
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
  assert.ok([200, 201].includes(ticket.status), `票据失败 ${tag}: ${JSON.stringify(ticket.body)}`)
  const etags = {}
  for (const put of ticket.body.puts) {
    const idx = ['L0', 'L1', 'L2'].indexOf(put.layer)
    const r = await fetch(put.url, { method: 'PUT', headers: put.headers || {}, body: bytes[idx] })
    assert.equal(r.status, 200, `PUT 失败 ${tag}/${put.layer}`)
    etags[put.layer] = r.headers.get('etag')
  }
  const body = { upload_id: ticket.body.upload_id, etags }
  if (label?.caption) body.caption = label.caption
  if (label?.tags) body.tags = label.tags
  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, { method: 'POST', token, body })
  assert.ok([200, 201].includes(confirm.status), `confirm 失败 ${tag}: ${JSON.stringify(confirm.body)}`)
  return { assetId: ticket.body.asset_id, uploadId: ticket.body.upload_id, etags }
}

const query = (token, text, topK = 9) =>
  api('/v1/dialog/query', {
    method: 'POST',
    token,
    body: { text, input_modality: 'text', top_k: topK }
  })
const idsOf = (r) => r.body.result.items.map((i) => i.asset_id)

before(async () => {
  await startServer()
  const a = await login('label-e2e-A')
  S.hhA = a.hh
  S.tokenA = a.token
  const b = await login('label-e2e-B')
  S.tokenB = b.token

  const labeled = await uploadAsset(S.tokenA, shaFor('00000006', 1), 'label-e2e-labeled', {
    caption: '獭祭 清酒 酒杯',
    tags: ['日式', '聚会']
  })
  S.labeled = labeled.assetId

  const locked = await uploadAsset(S.tokenA, shaFor('00000008', 2), 'label-e2e-locked', {
    caption: '用户手写的周岁宴',
    tags: ['家人']
  })
  S.locked = locked.assetId
  S.lockedTicket = { uploadId: locked.uploadId, etags: locked.etags }

  // 没有标签的资产：兜底词表仍可被「海边」命中，证明链路没被打标故障拖垮
  const plain = await uploadAsset(S.tokenA, shaFor('00000006', 3), 'label-e2e-plain')
  S.plain = plain.assetId

  const foreign = await uploadAsset(S.tokenB, shaFor('00000006', 4), 'label-e2e-foreign', {
    caption: '獭祭 清酒 酒杯'
  })
  S.foreign = foreign.assetId
})

after(async () => {
  await stopServer()
  fs.rmSync(DB_DIR, { recursive: true, force: true })
  fs.rmSync(OBJ_DIR, { recursive: true, force: true })
})

/* ==================== 命中 / 未命中 ==================== */

test('既有自动打标词可被查询命中，且唯一命中本户资产', async () => {
  const r = await query(S.tokenA, '找獭祭的照片', 9)
  assert.ok([200, 201].includes(r.status), JSON.stringify(r.body))
  assert.equal(r.body.result.status, 'matched')
  assert.deepEqual(idsOf(r), [S.labeled])
})

test('未命中明确「没找到」：不按坐标 / 文件名 / 上传时间猜地点', async () => {
  const r = await query(S.tokenA, '找饕餮貔貅的照片', 9)
  assert.ok([200, 201].includes(r.status), JSON.stringify(r.body))
  assert.equal(r.body.result.status, 'not_found')
  assert.deepEqual(r.body.result.items, [])
  const raw = JSON.stringify(r.body)
  assert.equal(raw.includes('location'), false)
  assert.equal(raw.includes('GPS'), false)
})

test('跨户：别户写的同一个标签词在本户零命中', async () => {
  const r = await query(S.tokenA, '找清酒的照片', 9)
  assert.equal(r.body.result.status, 'matched')
  assert.equal(idsOf(r).includes(S.foreign), false)
  const b = await query(S.tokenB, '找清酒的照片', 9)
  assert.deepEqual(idsOf(b), [S.foreign])
})

/* ==================== 检索阶段不依赖 ai-service ==================== */

test('注入 ai-service 不可达：打标任务失败但查询仍可用', async () => {
  // 等后台 worker 至少扫一轮（LABEL_SCAN_MS=200，连接端口 9 必然拒绝）。
  // 用没有用户手填描述的 plain 资产：它才会真的走 VLM，从而暴露上游不可达。
  const deadline = Date.now() + 8000
  let view = null
  let last = ''
  while (Date.now() < deadline) {
    const status = await api(`/v1/assets/${S.plain}/label-job`, { token: S.tokenA })
    last = `${status.status}:${JSON.stringify(status.body)}`
    // 上游失败后任务处于 queued + 退避等待重试，status 仍是 queued；
    // 「已结算」的判据是 last_error_code 非空，不是终态。
    if (status.status === 200 && status.body.last_error_code) {
      view = status.body
      break
    }
    await new Promise((r) => setTimeout(r, 200))
  }
  assert.ok(view, `后台打标任务应留下错误码（实际 ${last}）\n${S.log.slice(-1500)}`)
  assert.ok(view.last_error_code, 'ai-service 不可达应留下枚举错误码，不静默')
  const raw = JSON.stringify(view)
  assert.equal(raw.includes(locationKeyword()), false, '任务状态体不泄露文字 / 坐标')

  // 检索仍由既有 2-gram 索引完成，不调 AI
  const r = await query(S.tokenA, '找酒杯的照片', 9)
  assert.equal(r.body.result.status, 'matched')
  assert.ok(idsOf(r).includes(S.labeled))
  assert.equal(idsOf(r).includes(S.plain), false, '没有标注的资产不因上游故障被硬塞进结果')
})

/* ==================== 用户手填锁定 ==================== */

test('存量后台补标不覆盖用户手填描述（label_assets.mjs 锁定态）', async () => {
  const beforeQuery = await query(S.tokenA, '找周岁宴的照片', 9)
  assert.deepEqual(idsOf(beforeQuery), [S.locked])

  await stopServer()
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-e2e-json-'))
  const plan = path.join(tmp, 'plan.json')
  fs.writeFileSync(
    plan,
    JSON.stringify({ assets: [{ asset_id: S.locked, caption: '后台试图覆盖的旅行词' }] }, null, 2)
  )
  try {
    const run = spawnSync(process.execPath, ['scripts/label_assets.mjs', '--household', S.hhA, '--file', plan], {
      cwd: ROOT,
      env: baseEnv(),
      encoding: 'utf8',
      timeout: 60000
    })
    assert.equal(run.status, 0, `${run.stdout || ''}${run.stderr || ''}`)
    assert.match(run.stdout, /locked=1/, '用户手填必须计入锁定，不能被机器覆盖')
    assert.match(run.stderr, /锁定态/, '锁定不能静默跳过')

    process.env.DB_DRIVER = 'pglite'
    process.env.PGLITE_PATH = DB_DIR
    const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
    const db = await Db.open()
    try {
      const row = await db.one(
        `SELECT search_text, label_source FROM asset_index WHERE asset_id = $1`,
        [S.locked]
      )
      assert.equal(row.search_text, '用户手写的周岁宴 家人')
      assert.equal(row.label_source, 'user')
    } finally {
      await db.close()
    }
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true })
  }
})

/** 测试里只用来断言「状态体没有明文文字」的关键字，避免把 caption 内容写进断言字面量 */
function locationKeyword() {
  return '周岁宴'
}
