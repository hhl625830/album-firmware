/**
 * asset-semantics-e2e.mjs — T01 A02 数据契约端到端门禁
 *
 * 真起 backend（pglite 文件库 + local 存储），逐条断言架构 §4.1 / §4.2 的硬约束：
 *   ① 新列 / 新索引 / album_prefs FORCE RLS + policy 存在，禁字段不存在
 *   ② 跨户召回 = 0（列表 / confirm / favorite 三入口）
 *   ③ captured_at 缺失 → capture_time:null，绝不用 upload_time 兜底
 *   ④ favorite 默认 false，唯一写者是 POST /v1/assets/:id/favorite
 *   ⑤ body / query 出现 household_id → 400 HOUSEHOLD_ID_FORBIDDEN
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
const PORT = Number(process.env.ASSET_SEMANTICS_PORT || 8132)
const BASE = `http://127.0.0.1:${PORT}`
const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-semantics-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-semantics-obj-'))

const S = {
  server: null,
  log: '',
  hhA: '',
  hhB: '',
  tokenA: '',
  tokenB: '',
  assetA: '',
  assetB: '',
  uploadA: ''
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
    JWT_SECRET: 'asset-semantics-secret',
    STORAGE_SECRET: 'asset-semantics-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    INDEX_MODE: 'mock',
    ASR_MODE: 'mock',
    SEARCH_ENGINE: 'mock-lexical',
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
  assert.ok([200, 201].includes(res.status), `登录失败 ${res.status}: ${JSON.stringify(res.body)}`)
  return { hh: res.body.household_id, token: res.body.token }
}

/** 完整走 票据 → 三层 PUT → confirm；额外字段按 opts 选传，老调用方形状保持不变 */
async function uploadAsset(token, tag, opts = {}) {
  const layers = [
    { layer: 'L0', width: 1024, height: 768 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
  const bytes = [fakeImage(tag + 'L0'), fakeImage(tag + 'L1', 400), fakeImage(tag + 'L2', 200)]
  const sha = createHash('sha256').update(tag + '-sha').digest('hex')
  const ticket = await api('/v1/uploads/tickets', {
    method: 'POST',
    token,
    body: {
      filename: `${tag}.jpg`,
      content_sha256: sha,
      bytes: bytes.reduce((n, b) => n + b.length, 0),
      layers,
      ...(opts.capturedAt ? { captured_at: opts.capturedAt } : {}),
      ...(opts.ticketExtra || {})
    }
  })
  assert.ok([200, 201].includes(ticket.status), `票据失败 ${tag}: ${JSON.stringify(ticket.body)}`)

  const etags = {}
  for (const put of ticket.body.puts) {
    const idx = ['L0', 'L1', 'L2'].indexOf(put.layer)
    const res = await fetch(put.url, {
      method: 'PUT',
      headers: put.headers || {},
      body: bytes[idx]
    })
    assert.equal(res.status, 200, `PUT 失败 ${tag}/${put.layer}`)
    etags[put.layer] = res.headers.get('etag')
  }

  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: ticket.body.upload_id, etags, ...(opts.confirmExtra || {}) }
  })
  assert.ok([200, 201].includes(confirm.status), `confirm 失败 ${tag}: ${JSON.stringify(confirm.body)}`)
  return {
    assetId: ticket.body.asset_id,
    uploadId: ticket.body.upload_id,
    etags
  }
}

async function listOf(token) {
  const res = await api('/v1/assets?limit=20', { token })
  assert.equal(res.status, 200, JSON.stringify(res.body))
  return res.body.items
}

async function stopServer() {
  if (!S.server) return
  const child = S.server
  S.server = null
  child.kill('SIGKILL')
  await new Promise((resolve) => child.once('exit', resolve))
}

before(async () => {
  S.server = spawn(process.execPath, ['dist/main.js'], {
    cwd: ROOT,
    env: baseEnv(),
    stdio: ['ignore', 'pipe', 'pipe']
  })
  S.server.stdout.on('data', (d) => (S.log += d.toString()))
  S.server.stderr.on('data', (d) => (S.log += d.toString()))
  const health = await waitReady()
  assert.equal(health.ok, true)

  const a = await login('asset-semantics-A')
  const b = await login('asset-semantics-B')
  S.hhA = a.hh
  S.tokenA = a.token
  S.hhB = b.hh
  S.tokenB = b.token

  // A 户：带拍摄时间 + 票据元数据，confirm 再用 COALESCE 覆盖 media_type / phash。
  // confirm 里故意带 favorite:true —— 它**不是**收藏的写者，列表必须仍为 false。
  const assetA = await uploadAsset(S.tokenA, 'with-capture', {
    capturedAt: '2025-08-11T10:22:31Z',
    ticketExtra: { media_type: 'image/jpeg', perceptual_hash: '0123456789abcdef' },
    confirmExtra: { media_type: 'image/png', perceptual_hash: 'FEDCBA9876543210', favorite: true }
  })
  S.assetA = assetA.assetId
  S.uploadA = assetA.uploadId

  // B 户：不传 captured_at（与旧调用方完全一致），用于 null 不兜底与跨户红队
  const assetB = await uploadAsset(S.tokenB, 'no-capture')
  S.assetB = assetB.assetId
})

after(async () => {
  await stopServer()
  fs.rmSync(DB_DIR, { recursive: true, force: true })
  fs.rmSync(OBJ_DIR, { recursive: true, force: true })
})

/* ==================== HTTP 契约 ==================== */

test('列表 DTO：capture_time 缺失为 null（不兜底），favorite 默认 false，confirm 不是收藏写者', async () => {
  const aItems = await listOf(S.tokenA)
  const a = aItems.find((i) => i.asset_id === S.assetA)
  assert.ok(a, 'A 户应能看到自己的资产')
  assert.equal(a.capture_time, '2025-08-11T10:22:31.000Z')
  assert.ok(a.upload_time && a.upload_time !== a.capture_time, 'upload_time 来自 created_at')
  assert.equal(a.favorite, false, 'confirm 里的 favorite:true 必须被忽略')
  assert.equal(a.media_type, 'image/png', 'confirm 可选覆盖票据阶段写入的 media_type')
  assert.equal(typeof a.thumb_url, 'string')
  assert.equal(typeof a.preview_url, 'string')

  const bItems = await listOf(S.tokenB)
  const b = bItems.find((i) => i.asset_id === S.assetB)
  assert.ok(b, 'B 户应能看到自己的资产')
  assert.equal(b.capture_time, null, '缺 captured_at 必须返回 null，禁止 upload_time 兜底')
  assert.ok(b.upload_time, 'upload_time 本身就是 created_at，不受拍摄时间缺失影响')
  assert.equal(b.favorite, false)
  assert.equal(b.media_type, null)
})

test('跨户召回 = 0：列表 / confirm / favorite 三入口都拿不到别户资产', async () => {
  const bItems = await listOf(S.tokenB)
  assert.equal(bItems.filter((i) => i.asset_id === S.assetA).length, 0, 'B 户列表不得出现 A 户资产')

  // 用 B 的会话确认 A 的 upload_id：必须 404（不是 400，不泄露资产存在性）
  const stolenConfirm = await api(`/v1/assets/${S.assetA}/confirm`, {
    method: 'POST',
    token: S.tokenB,
    body: { upload_id: S.uploadA, etags: {} }
  })
  assert.equal(stolenConfirm.status, 404, JSON.stringify(stolenConfirm.body))
  assert.ok(
    ['UPLOAD_NOT_FOUND', 'ASSET_NOT_FOUND'].includes(stolenConfirm.body.code),
    '跨户 confirm 必须是 404 族，不泄露资产存在性'
  )

  const stolenFavorite = await api(`/v1/assets/${S.assetA}/favorite`, {
    method: 'POST',
    token: S.tokenB,
    body: { favorite: true }
  })
  assert.equal(stolenFavorite.status, 404, JSON.stringify(stolenFavorite.body))
})

test('household_id 出现在 body / query 一律 400 HOUSEHOLD_ID_FORBIDDEN', async () => {
  const inBody = await api('/v1/uploads/tickets', {
    method: 'POST',
    token: S.tokenA,
    body: {
      filename: 'x.jpg',
      content_sha256: 'a'.repeat(64),
      bytes: 100,
      layers: [
        { layer: 'L0', width: 10, height: 10 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ],
      household_id: S.hhB
    }
  })
  assert.equal(inBody.status, 400, JSON.stringify(inBody.body))
  assert.equal(inBody.body.code, 'HOUSEHOLD_ID_FORBIDDEN')

  const inQuery = await api(`/v1/assets?limit=20&household_id=${S.hhB}`, { token: S.tokenA })
  assert.equal(inQuery.status, 400, JSON.stringify(inQuery.body))
  assert.equal(inQuery.body.code, 'HOUSEHOLD_ID_FORBIDDEN')

  const inFavoriteBody = await api(`/v1/assets/${S.assetA}/favorite`, {
    method: 'POST',
    token: S.tokenA,
    body: { favorite: true, household_id: S.hhB }
  })
  assert.equal(inFavoriteBody.status, 400, JSON.stringify(inFavoriteBody.body))
  assert.equal(inFavoriteBody.body.code, 'HOUSEHOLD_ID_FORBIDDEN')
})

test('favorite 唯一写者：只有 POST /v1/assets/:id/favorite 改变状态，且缺 boolean 报 400', async () => {
  const bad = await api(`/v1/assets/${S.assetA}/favorite`, {
    method: 'POST',
    token: S.tokenA,
    body: {}
  })
  assert.equal(bad.status, 400)

  const on = await api(`/v1/assets/${S.assetA}/favorite`, {
    method: 'POST',
    token: S.tokenA,
    body: { favorite: true }
  })
  assert.ok([200, 201].includes(on.status), JSON.stringify(on.body))
  assert.deepEqual(on.body, { asset_id: S.assetA, favorite: true })

  let items = await listOf(S.tokenA)
  assert.equal(items.find((i) => i.asset_id === S.assetA).favorite, true)

  const off = await api(`/v1/assets/${S.assetA}/favorite`, {
    method: 'POST',
    token: S.tokenA,
    body: { favorite: false }
  })
  assert.deepEqual(off.body, { asset_id: S.assetA, favorite: false })
  items = await listOf(S.tokenA)
  assert.equal(items.find((i) => i.asset_id === S.assetA).favorite, false)
})

/* ==================== 落库结构 / RLS（停服务后直接读库） ==================== */

test('迁移：三列 + 索引 + album_prefs FORCE RLS / policy 存在，禁字段为 0，RLS 跨户为 0', async () => {
  await stopServer()
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = DB_DIR
  const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
  const db = await Db.open()
  try {
    const cols = await db.query(
      `SELECT table_name, column_name FROM information_schema.columns WHERE table_schema = 'public'`
    )
    const names = (table) => cols.filter((c) => c.table_name === table).map((c) => c.column_name)
    const forbidden = cols.filter((c) => ['original_uri', 'location'].includes(c.column_name))
    assert.deepEqual(forbidden, [], '禁止出现 original_uri / location 列')
    for (const col of ['favorite', 'media_type', 'perceptual_hash']) {
      assert.ok(names('assets').includes(col), `assets 缺少新列 ${col}`)
    }
    assert.ok(!names('assets').includes('upload_time'), '不新增 upload_time 列')

    const idx = await db.query(
      `SELECT indexname FROM pg_indexes WHERE schemaname = 'public' AND indexname = 'assets_household_phash_idx'`
    )
    assert.equal(idx.length, 1, '缺 assets_household_phash_idx 部分索引')

    const rel = await db.one(
      `SELECT relrowsecurity, relforcerowsecurity FROM pg_class WHERE relname = 'album_prefs' AND relkind = 'r'`
    )
    assert.ok(rel, 'album_prefs 表不存在')
    assert.equal(rel.relrowsecurity, true, 'album_prefs 未 ENABLE RLS')
    assert.equal(rel.relforcerowsecurity, true, 'album_prefs 未 FORCE RLS')
    // pg_policies 在 pg / pglite 都有；列名用 qual / with_check（不依赖新版 using_expression）
    const policies = await db.query(
      `SELECT policyname, qual, with_check FROM pg_policies
        WHERE schemaname = 'public' AND tablename = 'album_prefs'`
    )
    assert.equal(policies.length, 1, 'album_prefs policy 数量应为 1')
    assert.equal(policies[0].policyname, 'album_prefs_tenant')
    assert.ok(String(policies[0].qual).includes('app.household_id'), 'policy USING 未用会话注入的 household_id')
    assert.ok(String(policies[0].with_check).includes('app.household_id'), 'policy WITH CHECK 未用会话注入的 household_id')

    // 唯一注入点：withHousehold 写一行，本户可读、他户读不到。
    // pglite 以 superuser 运行，BYPASSRLS 会绕过 FORCE RLS —— 这里临时造一个
    // 非特权角色并在事务内 SET LOCAL ROLE，才能真实验证 policy 生效（测试专用，不落迁移）。
    await db.withHousehold(S.hhA, async (q) => {
      await q(
        `INSERT INTO album_prefs (household_id, template_id, enabled) VALUES ($1, 'recent_upload', true)
          ON CONFLICT (household_id, template_id) DO UPDATE SET enabled = EXCLUDED.enabled`,
        [S.hhA]
      )
    })
    await db.query(
      `DO $$ BEGIN
         IF NOT EXISTS (SELECT 1 FROM pg_roles WHERE rolname = 'asset_semantics_probe') THEN
           CREATE ROLE asset_semantics_probe;
         END IF;
       END $$`
    )
    await db.query('GRANT USAGE ON SCHEMA public TO asset_semantics_probe')
    await db.query('GRANT SELECT ON album_prefs TO asset_semantics_probe')
    const readAsTenant = (householdId) =>
      db.withHousehold(householdId, async (q) => {
        await q('SET LOCAL ROLE asset_semantics_probe')
        return q(`SELECT household_id FROM album_prefs WHERE template_id = 'recent_upload'`)
      })
    const own = await readAsTenant(S.hhA)
    assert.equal(own.length, 1, '本户经 withHousehold 应读到自己的偏好')
    const other = await readAsTenant(S.hhB)
    assert.equal(other.length, 0, 'FORCE RLS 下跨户读取必须为 0')

    // 无上下文读取：Postgres 返回 0 行；pglite 会把空串 cast uuid 报 22P02。
    // 两种驱动都证明「没有注入就不能拿到数据」，这里只断言不会返回行。
    await db.query('SET ROLE asset_semantics_probe')
    let noCtxRows = []
    try {
      noCtxRows = await db.query(`SELECT household_id FROM album_prefs WHERE template_id = 'recent_upload'`)
    } catch (err) {
      assert.equal(String(err.code || ''), '22P02', '无上下文只允许因缺 GUC 被拒，不能是别的错误')
    }
    assert.equal(noCtxRows.length, 0, '未注入 app.household_id 时读取必须为 0')
    await db.query('RESET ROLE')

    const prefsCol = cols.filter((c) => c.table_name === 'devices' && c.column_name === 'prefs')
    assert.equal(prefsCol.length, 1, 'devices 缺少 prefs 列')

    // A02 元数据确实落库；confirm 的 COALESCE 覆盖生效，且大小写归一
    const row = await db.one(
      `SELECT media_type, perceptual_hash, captured_at FROM assets WHERE id = $1`,
      [S.assetA]
    )
    assert.equal(row.media_type, 'image/png')
    assert.equal(row.perceptual_hash, 'fedcba9876543210')
    assert.ok(row.captured_at, 'captured_at 应写入')
  } finally {
    await db.close()
  }
})
