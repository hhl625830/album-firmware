/**
 * labels-e2e.mjs — 语义标签 HTTP 端到端验收（confirm 带 caption/tags → 检索命中）
 *
 * 真起 backend（pglite memory:// + local 存储），走与线上相同的 Guard / Controller /
 * AssetService / ConversationService / SearchService 全链路，验证五件事：
 *   1. 带标签上传：caption/tags 落成 search_text，**取代** demo-vocab 兜底（同一 sha 前后对比）；
 *   2. 不带标签上传：行为与加标签之前完全一致（demo 兜底仍命中）；
 *   3. 再 confirm 一次带新标签：DO UPDATE 覆盖生效，旧词不再命中；
 *   4. 跨户/注入：他户查不到、household_id 与脏 tags/caption 一律 400；
 *   5. 存量补标签脚本：真库上跑得通，归属不符的条目按 skipped 计数、脏数据按 invalid 计数。
 */
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import { spawn, spawnSync } from 'node:child_process'
import { createHash, randomUUID } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const PORT = Number(process.env.LABELS_E2E_PORT || 8126)
const BASE = `http://127.0.0.1:${PORT}`
const CWD = path.resolve(import.meta.dirname, '..')
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-obj-'))

const S = {
  hhA: '',
  hhB: '',
  tokenA: '',
  tokenB: '',
  labeled: '', // 带标签（caption 秋千 蒲公英 / tags 后院 儿童）
  plain: '', // 不带标签，sha 主题桶 = 海边（demo-vocab 兜底）
  plainCat: '', // 不带标签，sha 主题桶 = 猫（给 asset_id 注入测试当靶子）
  confirmOf: {} // asset_id → confirm 返回体（断言字段集合用）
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
    JWT_SECRET: 'labels-e2e-secret',
    STORAGE_SECRET: 'labels-e2e-secret',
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

/**
 * 走完整上传契约：票据 → 三层 PUT → confirm。
 * label 不传 = 完全按老路径 confirm（不带 caption/tags），用于「行为不变」对照。
 * 返回 confirm 的原始响应，供调用方断言字段集合或做负向再 confirm。
 */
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
  assert.ok([200, 201].includes(ticket.status), `票据失败 ${tag}: ${ticket.status}`)
  assert.equal(ticket.body.deduped, false, `票据不应 deduped（${tag}）`)
  const etags = {}
  for (const put of ticket.body.puts) {
    const idx = ['L0', 'L1', 'L2'].indexOf(put.layer)
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: bytes[idx] })
    assert.equal(res.status, 200, `PUT 失败 ${tag}/${put.layer}`)
    etags[put.layer] = res.headers.get('etag')
  }
  const body = { upload_id: ticket.body.upload_id, etags }
  if (label) {
    if (label.caption !== undefined) body.caption = label.caption
    if (label.tags !== undefined) body.tags = label.tags
  }
  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, { method: 'POST', token, body })
  return { assetId: ticket.body.asset_id, uploadId: ticket.body.upload_id, etags, confirm }
}

/** 复用已上传资产再 confirm（续期/改标签都是同一张票，服务端不校验 confirmed_at） */
const reconfirm = (token, assetId, uploadId, etags, body) =>
  api(`/v1/assets/${assetId}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: uploadId, etags, ...body }
  })

const queryWith = (token, text, topK = 9) =>
  api('/v1/dialog/query', {
    method: 'POST',
    token,
    body: { text, input_modality: 'text', top_k: topK }
  })

const queryA = (text, topK = 9) => queryWith(S.tokenA, text, topK)
const idsOf = (r) => r.body.result.items.map((i) => i.asset_id)
const assertOk = (status) => assert.ok([200, 201].includes(status), `期望 2xx，实际 ${status}`)

before(async () => {
  server = spawn(process.execPath, ['dist/main.js'], {
    cwd: CWD,
    env: baseEnv(PORT, STORAGE_DIR),
    stdio: ['ignore', 'pipe', 'pipe']
  })
  server.stdout.on('data', (d) => (serverLog += d.toString()))
  server.stderr.on('data', (d) => (serverLog += d.toString()))
  await waitReady(BASE)

  const a = await createHousehold('labels-e2e-A', 'SN-LABEL-A')
  const b = await createHousehold('labels-e2e-B', 'SN-LABEL-B')
  S.hhA = a.hh
  S.tokenA = a.token
  S.hhB = b.hh
  S.tokenB = b.token

  /*
   * 关键对照：labeled 与 plain 用**同一个 sha 主题桶（06 = 海边）**。
   * plain 走 demo 兜底 → 「找海边」命中；labeled 落 pipeline 文本 → 同样 sha 却不再命中。
   * 这证明标签是**取代**兜底，而不是在兜底之上叠加。
   */
  const labeled = await uploadAsset(S.tokenA, shaFor('00000006', 1), 'label-1', {
    caption: '秋千 蒲公英',
    tags: ['后院', '儿童']
  })
  assert.equal(labeled.confirm.body.index_status, 'ready', 'mock 模式 confirm 后必须 ready')
  S.labeled = labeled.assetId
  S.confirmOf[labeled.assetId] = labeled.confirm.body
  S.labeledTicket = { uploadId: labeled.uploadId, etags: labeled.etags }

  const plain = await uploadAsset(S.tokenA, shaFor('00000006', 2), 'label-2')
  S.plain = plain.assetId
  S.confirmOf[plain.assetId] = plain.confirm.body
  S.plainTicket = { uploadId: plain.uploadId, etags: plain.etags }

  const cat = await uploadAsset(S.tokenA, shaFor('00000001', 3), 'label-3')
  S.plainCat = cat.assetId
  S.plainCatTicket = { uploadId: cat.uploadId, etags: cat.etags }

  // B 户也放一张海边的，确保「跨户若串了一定看得见」
  const bSea = await uploadAsset(S.tokenB, shaFor('00000006', 9), 'label-b1')
  S.bSea = bSea.assetId
})

after(() => {
  if (server) server.kill('SIGKILL')
  fs.rmSync(STORAGE_DIR, { recursive: true, force: true })
})

/* ==================== 契约形状：confirm 返回体不变 ==================== */

test('confirm 带标签时返回体仍是 4 个字段（asset_id / upload_status / index_status / bytes）', () => {
  for (const [assetId, body] of Object.entries(S.confirmOf)) {
    assert.deepEqual(
      Object.keys(body).sort(),
      ['asset_id', 'bytes', 'index_status', 'upload_status'],
      `${assetId} 返回体字段集合被改动`
    )
    assert.equal(body.asset_id, assetId)
    assert.equal(body.upload_status, 'verified')
    assert.equal(body.index_status, 'ready')
    assert.ok(Number.isFinite(body.bytes) && body.bytes > 0)
  }
})

/* ==================== 真文本生效（取代 demo 兜底） ==================== */

test('带标签上传：caption 里的独有词能命中该资产', async () => {
  const r = await queryA('找秋千的照片')
  assertOk(r.status)
  assert.equal(r.body.result.status, 'matched')
  assert.deepEqual(idsOf(r), [S.labeled], '「秋千」只写在 labeled 的 caption 里，结果必须唯一')
  assert.equal(r.body.result.items[0].low_confidence, false, '满分命中不该被标低置信')
})

test('同一 sha 主题桶（海边）不再因 demo 兜底而命中 labeled —— 标签是取代而非叠加', async () => {
  const r = await queryA('找海边的照片', 9)
  assertOk(r.status)
  assert.equal(r.body.result.status, 'matched')
  const ids = idsOf(r)
  assert.ok(ids.includes(S.plain), 'plain 未带标签，必须仍由 demo 兜底命中最相关主题')
  assert.equal(ids.includes(S.labeled), false, 'labeled 已被 pipeline 文本取代，不该再命中海边')
})

test('tags 也进入 search_text：用 tag 词命中', async () => {
  const r = await queryA('找后院的秋千')
  assertOk(r.status)
  assert.equal(r.body.result.status, 'matched')
  assert.equal(idsOf(r).includes(S.labeled), true, 'tag「后院」应参与词面匹配')
})

/* ==================== 不带标签：老行为不变 ==================== */

test('不带标签上传：没有 caption/tags 时仍由 demoTextFor 兜底命中', async () => {
  const r = await queryA('找海边的照片', 9)
  const ids = idsOf(r)
  assert.equal(ids.includes(S.plain), true)
  assert.equal(ids.includes(S.plainCat), false, '猫主题桶不该被海边 query 命中')
})

test('不带标签上传的 confirm 返回体与带标签时同构（同一套字段）', () => {
  const body = S.confirmOf[S.plain]
  assert.deepEqual(Object.keys(body).sort(), ['asset_id', 'bytes', 'index_status', 'upload_status'])
})

/* ==================== 覆盖生效（DO UPDATE） ==================== */

test('再 confirm 一次带新标签：新词命中、旧词不再命中（search_text 被覆盖）', async () => {
  const t = S.labeledTicket
  const re = await reconfirm(S.tokenA, S.labeled, t.uploadId, t.etags, {
    caption: '洒水壶 阳台',
    tags: ['园艺']
  })
  assertOk(re.status)
  assert.deepEqual(Object.keys(re.body).sort(), ['asset_id', 'bytes', 'index_status', 'upload_status'])

  const old = await queryA('找秋千的照片')
  assert.equal(idsOf(old).includes(S.labeled), false, '旧标签已被覆盖，不该再命中')

  const fresh = await queryA('找洒水壶的照片')
  assert.equal(fresh.body.result.status, 'matched')
  assert.deepEqual(idsOf(fresh), [S.labeled])
})

test('再 confirm 回原始标签：旧词恢复命中（upsert 可重复执行）', async () => {
  const t = S.labeledTicket
  const re = await reconfirm(S.tokenA, S.labeled, t.uploadId, t.etags, {
    caption: '秋千 蒲公英',
    tags: ['后院', '儿童']
  })
  assertOk(re.status)
  const back = await queryA('找秋千的照片')
  assert.deepEqual(idsOf(back), [S.labeled])
  const gone = await queryA('找洒水壶的照片')
  assert.equal(idsOf(gone).includes(S.labeled), false)
})

/* ==================== 跨户零泄漏 ==================== */

test('跨户：A 户的标签词在 B 户查询里零命中', async () => {
  for (const word of ['找秋千的照片', '找蒲公英的照片', '找后院']) {
    const r = await queryWith(S.tokenB, word, 9)
    assertOk(r.status)
    assert.deepEqual(idsOf(r), [], `B 户不该命中 A 户标签：${word}`)
    assert.equal(r.body.result.status, 'not_found')
  }
  // 反向：B 户自己的海边照片仍能被自己搜到（证明上面不是「全都搜不到」的假绿）
  const bSea = await queryWith(S.tokenB, '找海边的照片', 9)
  assert.equal(idsOf(bSea).includes(S.bSea), true)
})

/* ==================== 注入与脏数据：一律 400 ==================== */

test('注入：confirm body 带 household_id → 400 HOUSEHOLD_ID_FORBIDDEN（且未确认上传）', async () => {
  const u = await uploadAsset(S.tokenA, shaFor('00000007', 11), 'label-inj-1')
  assert.equal(u.confirm.body.index_status, 'ready') // 先正常确认，确保资产可用
  const r = await reconfirm(S.tokenA, u.assetId, u.uploadId, u.etags, {
    caption: '火箭',
    household_id: S.hhB
  })
  assert.equal(r.status, 400)
  assert.equal(r.body.code, 'HOUSEHOLD_ID_FORBIDDEN')
})

test('脏数据：tags 不是数组 → 400 INVALID_ARGUMENT，且整笔 confirm 回滚（caption 也没落库）', async () => {
  const u = await uploadAsset(S.tokenA, shaFor('00000007', 12), 'label-bad-1')
  const r = await reconfirm(S.tokenA, u.assetId, u.uploadId, u.etags, {
    caption: '獭祭 清酒', // caption 本身合法，单独给是会被接受的
    tags: '太空' // 类型错 → 整笔 400 + 事务回滚
  })
  assert.equal(r.status, 400)
  assert.equal(r.body.code, 'INVALID_ARGUMENT')

  // 回滚证据：合法的 caption 词也不该落进 search_text（否则就是「一半成功」）
  const leaked = await queryA('找獭祭的照片')
  assert.equal(idsOf(leaked).includes(u.assetId), false, '被 400 拒绝的 confirm 不该留下半截标签')
})

test('脏数据：tags 含非字符串项 → 400 INVALID_ARGUMENT', async () => {
  const u = await uploadAsset(S.tokenA, shaFor('00000007', 13), 'label-bad-2')
  const r = await reconfirm(S.tokenA, u.assetId, u.uploadId, u.etags, { tags: ['太空', 42] })
  assert.equal(r.status, 400)
  assert.equal(r.body.code, 'INVALID_ARGUMENT')
})

test('脏数据：超长 caption → 400 INVALID_ARGUMENT', async () => {
  const u = await uploadAsset(S.tokenA, shaFor('00000007', 14), 'label-bad-3')
  const r = await reconfirm(S.tokenA, u.assetId, u.uploadId, u.etags, { caption: '海'.repeat(1000) })
  assert.equal(r.status, 400)
  assert.equal(r.body.code, 'INVALID_ARGUMENT')
})

/* ==================== 服务端不接受 asset_id 覆盖 ==================== */

test('body 里的 asset_id 不生效：标签只绑到路径里的 asset', async () => {
  const u = await uploadAsset(S.tokenA, shaFor('00000007', 15), 'label-id-1')
  const r = await reconfirm(S.tokenA, u.assetId, u.uploadId, u.etags, {
    caption: '潜水艇 深蓝',
    asset_id: S.plain // 试图把标签写到别人身上
  })
  assertOk(r.status)
  assert.equal(r.body.asset_id, u.assetId, '返回的 asset_id 必须是路径里的那张')

  const hit = await queryA('找潜水艇的照片')
  assert.deepEqual(idsOf(hit), [u.assetId], '标签只该落在路径 asset 上')
  assert.equal(idsOf(hit).includes(S.plain), false, 'body asset_id 绝不能劫持标签归属')
})

/* ==================== 存量补标签脚本 ==================== */

/** 起一个独立的文件型 pglite 库并跑迁移：脚本测试要一个真库，但不该污染服务器 */
function prepareScriptDb() {
  const dbDir = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-db-'))
  const env = { ...baseEnv(PORT + 100, STORAGE_DIR), PGLITE_PATH: dbDir }
  const migrated = spawnSync(process.execPath, ['dist/tools/migrate.js'], {
    cwd: CWD,
    env,
    encoding: 'utf8',
    timeout: 60000
  })
  assert.equal(migrated.status, 0, `迁移失败：${migrated.stdout || ''}${migrated.stderr || ''}`)
  return { dbDir, env }
}

function runLabelScript(args, env) {
  return spawnSync(process.execPath, ['scripts/label_assets.mjs', ...args], {
    cwd: CWD,
    env,
    encoding: 'utf8',
    timeout: 60000
  })
}

function writeJson(dir, name, doc) {
  const p = path.join(dir, name)
  fs.writeFileSync(p, JSON.stringify(doc, null, 2))
  return p
}

test('脚本：归属不符的资产按 skipped 计数，计数闭合且不崩', () => {
  const { dbDir, env } = prepareScriptDb()
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-json-'))
  try {
    // 合法 uuid，但库里没有这张资产（模拟「传错了户 / 已被删」）
    const file = writeJson(tmp, 'plan.json', {
      assets: [{ asset_id: randomUUID(), caption: '秋千 蒲公英', tags: ['后院'] }]
    })
    const r = runLabelScript(['--household', randomUUID(), '--file', file], env)
    assert.equal(r.status, 0, `脚本应正常退出：${r.stdout || ''}${r.stderr || ''}`)
    assert.match(r.stdout, /upserted=0 requeued=0 skipped=1 invalid=0 locked=0 total=1/, r.stdout)
    // WARN 走 stderr（console.warn）：不静默跳过是脚本的硬纪律，必须能被看见
    assert.match(r.stderr, /资产不属于户/, r.stderr)
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true })
    fs.rmSync(dbDir, { recursive: true, force: true })
  }
})

test('脚本：真实跑批把 search_text/source 写进 asset_index，且不动既有 embedding', async () => {
  const { dbDir, env } = prepareScriptDb()
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-json-'))
  const { PGlite } = await import('@electric-sql/pglite')
  const hh = randomUUID()
  const other = randomUUID()
  const aNew = randomUUID() // 库里没有 asset_index 行 → INSERT 分支
  const aSeed = randomUUID() // 已有 seed 行 → ON CONFLICT DO UPDATE 分支
  const aForeign = randomUUID() // 属于另一个户 → 必须跳过
  try {
    // 直接造库：脚本要真库才能验到 upsert 分支，服务器那份是 memory:// 借用不了
    const seed = new PGlite(dbDir)
    await seed.query('INSERT INTO households (id, name) VALUES ($1, $2)', [hh, '标签测试户'])
    await seed.query('INSERT INTO households (id, name) VALUES ($1, $2)', [other, '别人家'])
    for (const [id, owner] of [
      [aNew, hh],
      [aSeed, hh],
      [aForeign, other]
    ]) {
      await seed.query(
        `INSERT INTO assets (id, household_id, content_sha256, upload_status, index_status)
         VALUES ($1, $2, $3, 'verified', 'ready')`,
        [id, owner, createHash('sha256').update(id).digest('hex')]
      )
    }
    await seed.query(
      `INSERT INTO asset_index (asset_id, household_id, search_text, embedding, source, index_version)
       VALUES ($1, $2, '旧的种子词', '{0.5,0.5}'::double precision[], 'seed', 'v1')`,
      [aSeed, hh]
    )
    await seed.close()

    const file = writeJson(tmp, 'plan.json', {
      assets: [
        { asset_id: aNew, caption: '海边 落日', tags: ['度假', '度假'] },
        { asset_id: aSeed, caption: '灯塔 礁石', tags: ['海岸'] },
        { asset_id: aForeign, caption: '别人家的照片', tags: ['私密'] }
      ]
    })
    const r = runLabelScript(['--household', hh, '--file', file], env)
    assert.equal(r.status, 0, `脚本应正常退出：${r.stdout || ''}${r.stderr || ''}`)
    // mock 模式不重新入队（requeued=0），real 模式的行为由 real 重算专项验证覆盖
    assert.match(r.stdout, /upserted=2 requeued=0 skipped=1 invalid=0 locked=0 total=3/, r.stdout)

    const check = new PGlite(dbDir)
    try {
      const rows = await check.query(
        `SELECT asset_id, search_text, source, label_source, index_version, embedding
           FROM asset_index ORDER BY asset_id`
      )
      const byId = new Map(rows.rows.map((row) => [String(row.asset_id), row]))
      assert.equal(byId.size, 2, '只该有两行（外户那条不能写进来）')
      assert.equal(byId.has(aForeign), false, '跨户资产绝不能被写入索引')

      const inserted = byId.get(aNew)
      assert.equal(inserted.search_text, '海边 落日 度假', 'caption + 去重后的 tags')
      assert.equal(inserted.source, 'pipeline', '来源必须标 pipeline，评测可信度靠它')
      assert.equal(inserted.label_source, 'manual', '存量脚本写的是人工标签（锁定态）')
      assert.equal(inserted.index_version, 'v1')
      assert.equal(inserted.embedding, null, '脚本不产向量，embedding 必须留空')

      const updated = byId.get(aSeed)
      assert.equal(updated.search_text, '灯塔 礁石 海岸', 'seed 行被覆盖')
      assert.equal(updated.source, 'pipeline', '覆盖后来源要改成 pipeline')
      assert.equal(updated.label_source, 'manual', 'auto 行可被人工脚本覆盖并锁定')
      assert.deepEqual(
        Array.from(updated.embedding || []),
        [0.5, 0.5],
        '旧向量必须原样保留 —— embedding 归 indexer 管，补标签不该顺手清掉'
      )
    } finally {
      await check.close()
    }
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true })
    fs.rmSync(dbDir, { recursive: true, force: true })
  }
})

test('脚本：--dry-run 不连库、不写库，错误数据按 invalid 计数', () => {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-json-'))
  try {
    const file = writeJson(tmp, 'plan.json', {
      assets: [
        { asset_id: randomUUID(), caption: '海边 落日', tags: ['度假'] },
        { asset_id: 'not-a-uuid', caption: '脏数据' },
        { asset_id: randomUUID(), caption: '标签类型错', tags: '不是数组' },
        { asset_id: randomUUID(), caption: '', tags: [] }
      ]
    })
    // 故意不给任何 DB 配置：dry-run 必须在无库环境下也能预演
    const r = runLabelScript(['--household', randomUUID(), '--file', file, '--dry-run'], {
      PATH: process.env.PATH
    })
    assert.equal(r.status, 0, `dry-run 应正常退出：${r.stdout || ''}${r.stderr || ''}`)
    assert.match(r.stdout, /--dry-run：未写库/)
    assert.match(r.stdout, /将写 1 \/ 非法 3 \/ 共 4/, r.stdout)
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true })
  }
})

test('脚本：user / manual 与 user_label 任务一律计入 locked，文字不动', async () => {
  const { dbDir, env } = prepareScriptDb()
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-json-'))
  const { PGlite } = await import('@electric-sql/pglite')
  const hh = randomUUID()
  const aUser = randomUUID()
  const aJob = randomUUID()
  try {
    const seed = new PGlite(dbDir)
    await seed.query('INSERT INTO households (id, name) VALUES ($1, $2)', [hh, '锁定测试户'])
    for (const id of [aUser, aJob]) {
      await seed.query(
        `INSERT INTO assets (id, household_id, content_sha256, upload_status, index_status)
         VALUES ($1, $2, $3, 'verified', 'ready')`,
        [id, hh, createHash('sha256').update(id).digest('hex')]
      )
    }
    await seed.query(
      `INSERT INTO asset_index (asset_id, household_id, search_text, source, label_source, index_version)
       VALUES ($1, $2, '用户手写的周岁宴', 'pipeline', 'user', 'v1')`,
      [aUser, hh]
    )
    await seed.query(
      `INSERT INTO asset_index (asset_id, household_id, search_text, source, label_source, index_version)
       VALUES ($1, $2, '机器打的旧标签', 'pipeline', 'vlm', 'v1')`,
      [aJob, hh]
    )
    await seed.query(
      `INSERT INTO label_jobs (id, asset_id, household_id, status, skipped_reason)
       VALUES ($1, $2, $3, 'succeeded', 'user_label')`,
      [randomUUID(), aJob, hh]
    )
    await seed.close()

    const file = writeJson(tmp, 'plan.json', {
      assets: [
        { asset_id: aUser, caption: '不该覆盖的机器标签' },
        { asset_id: aJob, caption: '也不该覆盖' }
      ]
    })
    const r = runLabelScript(['--household', hh, '--file', file], env)
    assert.equal(r.status, 0, `脚本应正常退出：${r.stdout || ''}${r.stderr || ''}`)
    assert.match(r.stdout, /upserted=0 requeued=0 skipped=0 invalid=0 locked=2 total=2/, r.stdout)
    assert.match(r.stderr, /锁定态/, r.stderr)

    const check = new PGlite(dbDir)
    try {
      const rows = await check.query('SELECT asset_id, search_text, label_source FROM asset_index')
      const byId = new Map(rows.rows.map((row) => [String(row.asset_id), row]))
      assert.equal(byId.get(aUser).search_text, '用户手写的周岁宴')
      assert.equal(byId.get(aUser).label_source, 'user')
      assert.equal(byId.get(aJob).search_text, '机器打的旧标签')
      assert.equal(byId.get(aJob).label_source, 'vlm')
    } finally {
      await check.close()
    }
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true })
    fs.rmSync(dbDir, { recursive: true, force: true })
  }
})

test('脚本：缺 --file / --household 时给用法并以非零码退出（不静默成功）', () => {
  const noFile = runLabelScript(['--household', randomUUID()], { PATH: process.env.PATH })
  assert.equal(noFile.status, 2)
  assert.match(noFile.stderr, /必须提供 --file/)

  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-json-'))
  try {
    const file = writeJson(tmp, 'plan.json', { assets: [] })
    const noHousehold = runLabelScript(['--file', file], { PATH: process.env.PATH })
    assert.equal(noHousehold.status, 2)
    assert.match(noHousehold.stderr, /--household/)
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true })
  }
})
