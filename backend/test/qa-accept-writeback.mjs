/**
 * qa-accept-writeback.mjs — QA 独立验收：real / mock 两档回写语义（T05 必做 #2）
 *
 * 这个文件由 QA 独立编写，不复用工程师 label-worker.mjs 的断言。
 * 用外层环境变量 INDEX_MODE=real|mock 驱动同一个 harness，各自跑一遍：
 *   - real：VLM 回写成功后，同事务清 embedding（guard label_source='vlm'）
 *           + assets.index_status='queued'（guard index_status IN ready/failed）。
 *           index_version / model 仍逐字段不变。
 *   - mock：embedding / index_status / index_version / model 逐字段不变。
 * 另外验证 real 档的两道 SQL 守卫确实生效（锁定态不清向量；非 ready/failed 不入队）。
 *
 * 运行：
 *   INDEX_MODE=real node test/qa-accept-writeback.mjs
 *   INDEX_MODE=mock node test/qa-accept-writeback.mjs
 */
import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import { createHash, randomUUID } from 'node:crypto'
import http from 'node:http'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { createRequire } from 'node:module'

const require = createRequire(import.meta.url)
const ROOT = path.resolve(import.meta.dirname, '..')
const { Logger } = require('@nestjs/common')
const { Db, migrate } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
const { StorageService } = require(path.join(ROOT, 'dist', 'common', 'storage.js'))
const { CaptionClient } = require(path.join(ROOT, 'dist', 'label', 'caption-client.js'))
const { LabelJobService } = require(path.join(ROOT, 'dist', 'label', 'label-job.service.js'))
const { LabelWorker } = require(path.join(ROOT, 'dist', 'label', 'label.worker.js'))

const MODE = String(process.env.INDEX_MODE || 'mock').trim().toLowerCase()
assert.ok(MODE === 'real' || MODE === 'mock', '本测试必须由外层传 INDEX_MODE=real|mock')

const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'qa-writeback-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'qa-writeback-obj-'))
const CAPTION = { caption: 'QA独有天空彩虹', tags: ['QA标签风筝'], provider: 'mock', ms: 1 }
const S = { db: null, storage: null, worker: null, server: null, hh: '', calls: [] }

before(async () => {
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = DB_DIR
  process.env.STORAGE_DRIVER = 'local'
  process.env.STORAGE_DIR = OBJ_DIR
  process.env.INDEX_MODE = MODE // 各构造函数读取的就是它
  process.env.LABEL_ENABLED = 'false' // 不注册定时器，手动 scanOnce
  process.env.LABEL_SCAN_MS = '1000000'
  process.env.CAPTION_TIMEOUT_MS = '2000'
  process.env.ASR_MODE = 'mock'
  process.env.SEARCH_ENGINE = 'mock-lexical'

  Logger.overrideLogger({ log() {}, error() {}, warn() {}, debug() {}, verbose() {} })

  S.server = http.createServer((req, res) => {
    let raw = ''
    req.on('data', (c) => (raw += c))
    req.on('end', () => {
      S.calls.push(JSON.parse(raw))
      res.writeHead(200, { 'content-type': 'application/json' })
      res.end(JSON.stringify(CAPTION))
    })
  })
  await new Promise((r) => S.server.listen(0, '127.0.0.1', r))
  process.env.AI_SERVICE_URL = `http://127.0.0.1:${S.server.address().port}`

  S.db = await Db.open()
  await migrate(S.db, () => {})
  S.hh = randomUUID()
  await S.db.query('INSERT INTO households (id, name) VALUES ($1, $2)', [S.hh, 'qa-writeback'])
  S.storage = new StorageService()
  S.worker = new LabelWorker(S.db, S.storage, new LabelJobService(S.db), new CaptionClient())
})

after(async () => {
  if (S.db) await S.db.close()
  if (S.server) {
    S.server.closeAllConnections?.()
    await new Promise((r) => S.server.close(r))
  }
  fs.rmSync(DB_DIR, { recursive: true, force: true })
  fs.rmSync(OBJ_DIR, { recursive: true, force: true })
})

/**
 * 造资产：预置 asset_index（含非默认 embedding/index_version/model）与 label_jobs。
 * indexStatus / labelSource 可覆盖，用来验证两道 SQL 守卫。
 */
async function makeAsset({ indexStatus = 'ready', labelSource = 'auto' } = {}) {
  const assetId = randomUUID()
  const layers = {}
  for (const [name, w, h] of [['L0', 1024, 768], ['L1', 800, 480], ['L2', 320, 192]]) {
    const key = S.storage.keyOf(S.hh, assetId, name)
    const buf = Buffer.from(`qa-${assetId}-${name}`)
    const abs = path.join(OBJ_DIR, key)
    fs.mkdirSync(path.dirname(abs), { recursive: true })
    fs.writeFileSync(abs, buf)
    layers[name] = { key, etag: '"' + createHash('md5').update(buf).digest('hex') + '"', bytes: buf.length, width: w, height: h }
  }
  await S.db.query(
    `INSERT INTO assets (id, household_id, content_sha256, layers, upload_status, index_status)
     VALUES ($1, $2, $3, $4, 'verified', $5)`,
    [assetId, S.hh, createHash('sha256').update(assetId).digest('hex'), JSON.stringify(layers), indexStatus]
  )
  await S.db.query(
    `INSERT INTO asset_index
       (asset_id, household_id, search_text, source, label_source, embedding, index_version, model)
     VALUES ($1, $2, $3, 'pipeline', $4, '{0.11,0.22,0.33}', 'v2-QA', 'qa-old-model')`,
    [assetId, S.hh, 'QA旧文本', labelSource]
  )
  await S.db.tx((q) => new LabelJobService(S.db).enqueueInTx(q, assetId, S.hh))
  return assetId
}

const idx = (assetId) => S.db.one('SELECT * FROM asset_index WHERE asset_id=$1 AND household_id=$2', [assetId, S.hh])
const ast = (assetId) => S.db.one('SELECT index_status FROM assets WHERE id=$1 AND household_id=$2', [assetId, S.hh])

if (MODE === 'real') {
  test('REAL：VLM 回写成功后 embedding 被清空、index_status 入队，版本/模型不变', async () => {
    const a = await makeAsset()
    assert.equal(await S.worker.scanOnce(), 1)

    const row = await idx(a)
    assert.equal(row.search_text, 'QA独有天空彩虹 QA标签风筝', '文本按唯一装配点写入')
    assert.equal(row.label_source, 'vlm')
    assert.equal(row.source, 'pipeline')
    assert.equal(row.embedding, null, 'real 档必须清 embedding')
    assert.equal(row.index_version, 'v2-QA', 'index_version 逐字段不变')
    assert.equal(row.model, 'qa-old-model', 'model 逐字段不变')
    assert.equal((await ast(a)).index_status, 'queued', 'real 档 index_status=queued')
  })

  test('REAL 守卫①：label_source=user 锁定时不清 embedding、不入队、不改文本', async () => {
    const a = await makeAsset({ labelSource: 'user' })
    const before = await idx(a)
    assert.equal(await S.worker.scanOnce(), 1)

    const after = await idx(a)
    assert.equal(after.search_text, before.search_text, '用户文字不动')
    assert.equal(after.label_source, 'user')
    assert.deepEqual(after.embedding, before.embedding, '锁定态不清向量')
    assert.equal(after.index_version, before.index_version)
    assert.equal(after.model, before.model)
    assert.equal((await ast(a)).index_status, 'ready', '锁定态不 requeue')
  })

  test('REAL 守卫②：index_status 非 ready/failed 时 REQUEUE 不改写（guard 生效）', async () => {
    const a = await makeAsset({ indexStatus: 'processing' })
    assert.equal(await S.worker.scanOnce(), 1)
    const row = await idx(a)
    assert.equal(row.search_text, 'QA独有天空彩虹 QA标签风筝', '文本仍成功回写')
    assert.equal(row.embedding, null, 'embedding 仍按 label_source=vlm 清掉')
    assert.equal((await ast(a)).index_status, 'processing', 'index_status 守卫拦住 requeue')
  })

  test('REAL：源码中两句 real SQL 的守卫条件逐字存在（文本证据）', () => {
    const src = fs.readFileSync(path.join(ROOT, 'dist', 'label', 'label.worker.js'), 'utf8')
    assert.match(src, /embedding = NULL[\s\S]{0,80}label_source = 'vlm'/, 'CLEAR_EMBEDDING_SQL 带 label_source=vlm 守卫')
    assert.match(src, /index_status = 'queued'[\s\S]{0,120}index_status IN \('ready', 'failed'\)/, 'REQUEUE_ASSET_SQL 带 index_status 守卫')
  })
} else {
  test('MOCK：回写只动文本，embedding/index_status/index_version/model 逐字段不变', async () => {
    const a = await makeAsset()
    const before = await idx(a)
    const beforeStatus = (await ast(a)).index_status
    assert.equal(before.embedding != null, true, '前置：embedding 非空')
    assert.equal(await S.worker.scanOnce(), 1)

    const after = await idx(a)
    assert.equal(after.search_text, 'QA独有天空彩虹 QA标签风筝')
    assert.equal(after.label_source, 'vlm')
    assert.equal(after.source, 'pipeline')
    assert.deepEqual(after.embedding, before.embedding, 'mock 档 embedding 逐字段不变')
    assert.equal(after.index_version, before.index_version, 'mock 档 index_version 不变')
    assert.equal(after.model, before.model, 'mock 档 model 不变')
    assert.equal((await ast(a)).index_status, beforeStatus, 'mock 档 index_status 不变')
  })

  test('MOCK：源码中 real 附加 SQL 不在 mock 分支执行（cfg.index_mode 守卫存在）', () => {
    const src = fs.readFileSync(path.join(ROOT, 'dist', 'label', 'label.worker.js'), 'utf8')
    assert.match(src, /index_mode === ['"]real['"]/, 'worker 必须按 index_mode 分支')
    // 上一用例已用非空 embedding 证明 mock 档没有把它清成 NULL
    assert.equal(S.calls.length >= 1, true, '确认 VLM 确实被调过（回写路径真的走到）')
  })
}
