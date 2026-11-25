/**
 * label-worker.mjs — 打标 worker 功能级验收（7 组断言，全 mock、零供应商）
 *
 * 进程内直接装配 dist 里的 Db / StorageService / LabelJobService / CaptionClient /
 * LabelWorker / LabelController，用文件型 pglite + 本地对象 + 可编程的 /caption 桩：
 * 这样能逐字段断言 asset_index / label_jobs，也能捕获 Nest Logger 全文做脱敏扫描。
 *
 * 七组：① mock 确定性 ② 用户优先 ③ 跨户 ④ 失败可重试
 *      ⑤ 空标签 ⑥ L0 尺寸守卫 ⑦ 日志脱敏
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
const { LabelController } = require(path.join(ROOT, 'dist', 'label', 'label.controller.js'))

const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-worker-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-label-worker-obj-'))

const CAPTION_OK = { caption: '海边 落日', tags: ['度假', '夏日'], provider: 'mock', ms: 1 }
const CAPTION_EMPTY = { caption: '   ', tags: [], provider: 'mock', ms: 1 }

const S = {
  db: null,
  storage: null,
  jobs: null,
  worker: null,
  controller: null,
  server: null,
  hhA: '',
  hhB: '',
  logs: [],
  captionCalls: [],
  captionMode: 'ok'
}

/* ==================== 装配 ==================== */

before(async () => {
  // env 必须在各构造函数读取之前设好
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = DB_DIR
  process.env.STORAGE_DRIVER = 'local'
  process.env.STORAGE_DIR = OBJ_DIR
  process.env.INDEX_MODE = 'mock'
  process.env.LABEL_ENABLED = 'true'
  process.env.LABEL_SCAN_MS = '1000000' // 测试手动调 scanOnce，不让定时器插手
  process.env.CAPTION_TIMEOUT_MS = '300'
  process.env.ASR_MODE = 'mock'
  process.env.SEARCH_ENGINE = 'mock-lexical'

  // 捕获 Nest Logger 全文（不碰 stdout，node:test 自己的输出不受影响）
  S.logs = []
  Logger.overrideLogger({
    log: (m) => S.logs.push(String(m)),
    error: (m) => S.logs.push(String(m)),
    warn: (m) => S.logs.push(String(m)),
    debug: () => {},
    verbose: () => {}
  })

  // 可编程的 ai-service /caption 桩
  S.server = http.createServer((req, res) => {
    let raw = ''
    req.on('data', (chunk) => {
      raw += chunk
    })
    req.on('end', () => {
      let body = {}
      try {
        body = JSON.parse(raw)
      } catch {
        /* 桩只接受 JSON */
      }
      S.captionCalls.push(body)
      const mode = S.captionMode
      if (mode === 'timeout') {
        // 保持连接不响应，让外层 AbortSignal.timeout 先放弃
        setTimeout(() => {
          try {
            res.writeHead(200, { 'content-type': 'application/json' })
            res.end(JSON.stringify(CAPTION_OK))
          } catch {
            /* 客户端已断开 */
          }
        }, 2000)
        return
      }
      if (mode === 'error500') {
        res.writeHead(500, { 'content-type': 'application/json' })
        res.end(JSON.stringify({ code: 'UPSTREAM_ERROR', message: 'SECRET_MODEL_OUTPUT' }))
        return
      }
      const payload = mode === 'empty' ? CAPTION_EMPTY : CAPTION_OK
      res.writeHead(200, { 'content-type': 'application/json' })
      res.end(JSON.stringify(payload))
    })
  })
  await new Promise((resolve) => S.server.listen(0, '127.0.0.1', resolve))
  const port = S.server.address().port
  process.env.AI_SERVICE_URL = `http://127.0.0.1:${port}`

  S.db = await Db.open()
  await migrate(S.db, () => {})
  S.hhA = randomUUID()
  S.hhB = randomUUID()
  for (const h of [S.hhA, S.hhB]) {
    await S.db.query('INSERT INTO households (id, name) VALUES ($1, $2)', [h, 'worker-test'])
  }
  S.storage = new StorageService()
  S.jobs = new LabelJobService(S.db)
  S.worker = new LabelWorker(S.db, S.storage, S.jobs, new CaptionClient())
  S.controller = new LabelController(S.jobs)
})

after(async () => {
  if (S.db) await S.db.close()
  if (S.server) {
    S.server.closeAllConnections?.()
    await new Promise((resolve) => S.server.close(resolve))
  }
  fs.rmSync(DB_DIR, { recursive: true, force: true })
  fs.rmSync(OBJ_DIR, { recursive: true, force: true })
})

/* ==================== 工具 ==================== */

/**
 * 造一张已 verified 的资产 + 三层对象；可选预置 asset_index 与 label_jobs。
 * jobHousehold 允许与资产户号不同 —— 专门用来造跨户脏任务，验证 claim 双条件。
 */
async function makeAsset(householdId, opts = {}) {
  const {
    label = null,
    width = 1024,
    height = 768,
    maxAttempts = 3,
    enqueue = true,
    jobHousehold = householdId
  } = opts
  const assetId = randomUUID()
  const layers = {}
  for (const [name, w, h] of [
    ['L0', width, height],
    ['L1', 800, 480],
    ['L2', 320, 192]
  ]) {
    const key = S.storage.keyOf(householdId, assetId, name)
    const buf = Buffer.from([0xff, 0xd8, ...Buffer.from(`${assetId}${name}`), 0xff, 0xd9])
    const abs = path.join(OBJ_DIR, key)
    fs.mkdirSync(path.dirname(abs), { recursive: true })
    fs.writeFileSync(abs, buf)
    layers[name] = {
      key,
      etag: '"' + createHash('md5').update(buf).digest('hex') + '"',
      bytes: buf.length,
      width: w,
      height: h
    }
  }
  const sha = createHash('sha256').update(assetId).digest('hex')
  await S.db.query(
    `INSERT INTO assets (id, household_id, content_sha256, layers, upload_status, index_status)
     VALUES ($1, $2, $3, $4, 'verified', 'ready')`,
    [assetId, householdId, sha, JSON.stringify(layers)]
  )
  if (label) {
    await S.db.query(
      `INSERT INTO asset_index (asset_id, household_id, search_text, source, label_source, index_version)
       VALUES ($1, $2, $3, 'pipeline', $4, 'v1')`,
      [assetId, householdId, label.text, label.source]
    )
  }
  if (enqueue) {
    await S.db.tx((q) => S.jobs.enqueueInTx(q, assetId, jobHousehold))
    await S.db.query('UPDATE label_jobs SET max_attempts = $3 WHERE asset_id = $1 AND household_id = $2', [
      assetId,
      jobHousehold,
      maxAttempts
    ])
  }
  return assetId
}

const getIndex = (h, assetId) =>
  S.db.one('SELECT * FROM asset_index WHERE asset_id = $1 AND household_id = $2', [assetId, h])
const getJob = (h, assetId) =>
  S.db.one('SELECT * FROM label_jobs WHERE asset_id = $1 AND household_id = $2', [assetId, h])
const resetNextRun = (h, assetId) =>
  S.db.query('UPDATE label_jobs SET next_run_at = now() WHERE asset_id = $1 AND household_id = $2', [
    assetId,
    h
  ])
const ctx = (h) => ({ ctx: { householdId: h, kind: 'session', userId: 'u' } })
const logText = () => S.logs.join('\n')

/* ==================== ① mock 确定性 ==================== */

test('① mock 确定性：同一 caption 两次打标落同一 search_text，来源标 vlm', async () => {
  S.captionMode = 'ok'
  const a = await makeAsset(S.hhA)
  const b = await makeAsset(S.hhA)
  assert.equal(await S.worker.scanOnce(), 2)

  const ia = await getIndex(S.hhA, a)
  const ib = await getIndex(S.hhA, b)
  assert.equal(ia.search_text, '海边 落日 度假 夏日')
  assert.equal(ib.search_text, ia.search_text, '同 caption 两次产出必须逐字相同')
  assert.equal(ia.source, 'pipeline', 'source 只标写入通道，恒 pipeline')
  assert.equal(ia.label_source, 'vlm', '机器标签作者标 vlm')
  assert.equal((await getJob(S.hhA, a)).status, 'succeeded')
  assert.equal(S.captionCalls.length, 2)
  // 出网 body 只带 L0 字节编码，household_id 只是审计字段
  for (const call of S.captionCalls) {
    assert.deepEqual(Object.keys(call).sort(), ['household_id', 'image_b64', 'request_id'])
  }
})

/* ==================== ② 用户优先 ==================== */

test('② 用户手填锁定：VLM 不覆盖 user 标签，job 记 user_label 且不出网', async () => {
  const before = S.captionCalls.length
  const assetId = await makeAsset(S.hhA, { label: { text: '孩子的周岁宴', source: 'user' } })
  assert.equal(await S.worker.scanOnce(), 1)

  const row = await getIndex(S.hhA, assetId)
  assert.equal(row.search_text, '孩子的周岁宴', '手填语义必须原样保留')
  assert.equal(row.label_source, 'user')
  const job = await getJob(S.hhA, assetId)
  assert.equal(job.status, 'succeeded')
  assert.equal(job.skipped_reason, 'user_label')
  assert.equal(S.captionCalls.length, before, '锁定态不得调用 VLM')
})

/* ==================== ③ 跨户 ==================== */

test('③ 跨户：脏任务（asset 属 A、job 属 B）不被 claim，B 户查不到 A 户任务', async () => {
  const before = S.captionCalls.length
  const assetId = await makeAsset(S.hhA, { jobHousehold: S.hhB })
  await S.worker.scanOnce()

  const job = await getJob(S.hhB, assetId)
  assert.equal(job.status, 'queued', 'claim JOIN 带 household_id 双条件，脏任务不可领')
  assert.equal(await getIndex(S.hhA, assetId), null, 'A 户索引不该被 B 户任务写下任何文字')
  assert.equal(S.captionCalls.length, before, '跨户脏任务绝不出网')

  // 任务行归属 B，所以 B 能看到状态；但资产不属 B，worker 的 claim JOIN 双条件拦住了它。
  const viewB = await S.controller.status(ctx(S.hhB), assetId)
  assert.ok(viewB, '任务行属于 B 户，B 可查状态')
  await assert.rejects(
    () => S.controller.status(ctx(S.hhA), assetId),
    (e) => e.code === 'LABEL_JOB_NOT_FOUND',
    'A 户查不到绑在 B 户名下的任务（状态接口也带 household_id）'
  )
})

/* ==================== ⑤ 空标签（先于失败场景，避免熔断影响） ==================== */

test('⑤ 空标签：buildSearchText 返回 null → 不写 asset_index，记 empty_label', async () => {
  S.captionMode = 'empty'
  const assetId = await makeAsset(S.hhA)
  assert.equal(await S.worker.scanOnce(), 1)

  assert.equal(await getIndex(S.hhA, assetId), null, '空标签绝不写库，保留 seed/demo 兜底')
  const job = await getJob(S.hhA, assetId)
  assert.equal(job.status, 'succeeded')
  assert.equal(job.skipped_reason, 'empty_label')
  S.captionMode = 'ok'
})

/* ==================== ⑥ L0 尺寸守卫 ==================== */

test('⑥ L0 尺寸守卫：长边 >1024 直接 L0_TOO_LARGE，不出网、不回写', async () => {
  const before = S.captionCalls.length
  const assetId = await makeAsset(S.hhA, { width: 2000, height: 900 })
  assert.equal(await S.worker.scanOnce(), 1)

  const job = await getJob(S.hhA, assetId)
  assert.equal(job.last_error_code, 'L0_TOO_LARGE')
  assert.equal(Number(job.attempts), 1)
  assert.equal(await getIndex(S.hhA, assetId), null)
  assert.equal(S.captionCalls.length, before, '尺寸守卫在出网前，绝不缩放或重编码')
})

/* ==================== ④ 失败可重试（放最后，熔断状态不会污染前面的用例） ==================== */

test('④ 失败可重试：5xx 两次后 failed，人工 retry 后重跑成功', async () => {
  S.captionMode = 'error500'
  const assetId = await makeAsset(S.hhA, { maxAttempts: 2 })

  assert.equal(await S.worker.scanOnce(), 1)
  let job = await getJob(S.hhA, assetId)
  assert.equal(Number(job.attempts), 1)
  assert.equal(job.status, 'queued', '未达上限自动重试')
  assert.equal(job.last_error_code, 'UPSTREAM_ERROR')

  await resetNextRun(S.hhA, assetId) // 退避 5s，测试里直接把 next_run_at 拉回
  assert.equal(await S.worker.scanOnce(), 1)
  job = await getJob(S.hhA, assetId)
  assert.equal(Number(job.attempts), 2)
  assert.equal(job.status, 'failed', '达上限转永久 failed，等人工 retry')

  const view = await S.controller.status(ctx(S.hhA), assetId)
  assert.equal(view.status, 'failed')
  assert.deepEqual(Object.keys(view).sort(), [
    'asset_id', 'attempts', 'last_error_code', 'max_attempts',
    'next_run_at', 'skipped_reason', 'status', 'updated_at'
  ])
  assert.equal(JSON.stringify(view).includes('海边'), false, '状态接口不含任何文字字段')

  const retried = await S.controller.retry(ctx(S.hhA), assetId)
  assert.equal(retried.status, 'queued')
  assert.equal(retried.attempts, 0)
  assert.equal(retried.last_error_code, null)

  S.captionMode = 'ok'
  assert.equal(await S.worker.scanOnce(), 1)
  job = await getJob(S.hhA, assetId)
  assert.equal(job.status, 'succeeded')
  assert.equal((await getIndex(S.hhA, assetId)).search_text, '海边 落日 度假 夏日')
})

/* ==================== 小程序请求体快照（T04 向后兼容） ==================== */

test('小程序 uploader.js：不带描述时 confirm 请求体逐字段逐键序不变', (t) => {
  const uploader = path.resolve(
    ROOT,
    '../../PapillonLumi/wechat_miniprogram/miniprogram/album/utils/uploader.js'
  )
  if (!fs.existsSync(uploader)) {
    t.skip('小程序仓库不在此工作区')
    return
  }
  const src = fs.readFileSync(uploader, 'utf8')
  // 快照：bare 请求体只有这两个键，且顺序固定；可选字段只在 label 存在时追加。
  assert.match(src, /const body = \{ upload_id: uploadId, etags: etags \}/)
  assert.match(src, /if \(label\) \{[\s\S]*body\.caption = label\.caption[\s\S]*body\.tags = label\.tags/)
  assert.match(src, /confirm\(ticket\.asset_id, ticket\.upload_id, etags, keys\.confirm, \{ caption, tags \}\)/)
})

/* ==================== ⑦ 日志脱敏与格式 ==================== */

test('⑦ 日志脱敏：只有计数/枚举/asset_id，无 caption / tags / household / 图片 hash', () => {
  const logs = logText()
  assert.ok(logs.includes('label_ok asset='), logs)
  assert.ok(/label_ok asset=[0-9a-f-]+ caption_len=\d+ tags_count=\d+ provider=mock ms=1/.test(logs), logs)
  assert.ok(logs.includes('label_skip asset=') && logs.includes('reason=user_label'), logs)
  assert.ok(logs.includes('reason=empty_label'), logs)
  assert.ok(
    /label_fail asset=[0-9a-f-]+ code=L0_TOO_LARGE attempts=1/.test(logs),
    logs
  )
  assert.ok(/label_fail asset=[0-9a-f-]+ code=UPSTREAM_ERROR attempts=2/.test(logs), logs)
  assert.ok(/label_retry asset=[0-9a-f-]+ attempts=/.test(logs), logs)

  for (const secret of ['海边 落日', '度假', '夏日', '孩子的周岁宴', S.hhA, S.hhB, 'SECRET_MODEL_OUTPUT']) {
    assert.equal(logs.includes(secret), false, `日志里出现了不应记录的内容：${secret}`)
    assert.equal(logs.includes(encodeURIComponent(secret)), false)
  }
  assert.equal(logs.includes('image_b64'), false)
  // caption 明文长度是 8 码点；日志只能有 caption_len=<N>，不能有它的片段
  assert.equal(logs.includes('落日'), false)
})
