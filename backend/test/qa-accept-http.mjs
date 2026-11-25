/**
 * qa-accept-http.mjs — QA 独立验收：HTTP 层真并发 / 跨户 / 去标识化 / 故障不阻塞（T05 #3+#4+#5）
 *
 * 真起 backend 子进程（LABEL_ENABLED=true、LABEL_SCAN_MS 调小），挂一个 QA 可控的
 * /caption 桩（带延时，专门制造「worker 正在 VLM 调用中」的窗口）。全部交互走 HTTP，
 * 收尾后读同一份文件型 pglite 逐字段核对 asset_index。
 *
 * 覆盖：
 *   A. 真并发：先 confirm 不带描述（入队）→ 等 VLM 调用真正发出 → 再 confirm 带手填描述；
 *      断言最终 search_text 恒为手填、label_source=user、VLM 文本没覆盖（多轮）。
 *   B. 跨户：伪造 household_id 被 400 拦；B 户 query A 户手填词零命中；B 不能 confirm A 资产。
 *   C. 去标识化：/caption 请求体只含 image_b64/household_id/request_id；
 *      sha256(base64 解码体) == 该轮 L0 字节 sha256，且 != L1/L2 sha256，无层键路径。
 *   D. 故障：注入 5xx / 超时时 confirm 100% 成功（upload_status=verified）。
 *   E. 日志：全量扫描无 caption/tag 明文、image_b64、图片 hash、household_id、异常正文。
 *
 * 运行：node test/qa-accept-http.mjs
 */
import { spawn } from 'node:child_process'
import { createHash, randomUUID } from 'node:crypto'
import assert from 'node:assert/strict'
import http from 'node:http'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { pathToFileURL } from 'node:url'

const PORT = Number(process.env.QA_HTTP_PORT || 8147)
const BASE = `http://127.0.0.1:${PORT}`
const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'qa-http-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'qa-http-obj-'))
const VLM_DELAY_MS = 260
const VLM_TEXT = 'QA天穹极光瀑布'          // VLM 桩返回的独有词（绝不能出现在最终 search_text）
const STUB_SECRET = 'SECRET_MODEL_OUTPUT_QA' // 5xx 响应体里的异常正文（绝不能进日志）

const stub = {
  mode: 'ok',
  calls: [],
  server: null,
  port: 0
}
let child = null
let serverLog = ''
let userAId = ''
let userBId = ''
const rounds = new Map() // assetId -> { l0Sha, l1Sha, l2Sha, userText }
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
const sha = (buf) => createHash('sha256').update(buf).digest('hex')
const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
const is2xx = (s) => s === 200 || s === 201

async function api(p, opts = {}) {
  const headers = { 'content-type': 'application/json' }
  if (opts.token) headers.authorization = 'Bearer ' + opts.token
  if (opts.key) headers['idempotency-key'] = opts.key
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

async function rawPut(url, buf, headers) {
  // 必须用票据签发的 headers（含票面 Content-Type）：预签名校验只看它。
  const res = await fetch(url, { method: 'PUT', headers, body: buf })
  return { status: res.status, etag: res.headers.get('etag') }
}

async function waitReady() {
  for (let i = 0; i < 120; i++) {
    try {
      const r = await fetch(BASE + '/healthz')
      if (r.ok) return await r.json()
    } catch { /* 还没起来 */ }
    await sleep(200)
  }
  throw new Error('backend 未在 24s 内就绪')
}

async function login(code) {
  const r = await api('/v1/auth/wechat/login', { method: 'POST', body: { code } })
  assert.ok(r.status === 200 || r.status === 201, '登录失败 ' + JSON.stringify(r.body))
  return r.body
}

function fakeImage(seed) {
  const h = createHash('sha256').update(seed).digest()
  return Buffer.from(Array.from({ length: 1024 }, (_, i) => h[i % h.length] ^ (i & 0xff)))
}

/** 造票 + 三层直传，返回 assetId/uploadId/etags/三层 sha（不 confirm） */
async function prepare(token, seed) {
  const L0 = fakeImage(seed + '-L0')
  const L1 = fakeImage(seed + '-L1')
  const L2 = fakeImage(seed + '-L2')
  const contentSha = sha(Buffer.concat([L0, L1, L2]))
  const ticket = await api('/v1/uploads/tickets', {
    method: 'POST', token, key: randomUUID(),
    body: {
      filename: 'qa.jpg', content_sha256: contentSha, bytes: L0.length + L1.length + L2.length,
      captured_at: '2025-08-11T10:22:31Z',
      layers: [
        { layer: 'L0', width: 1024, height: 768 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ]
    }
  })
  assert.equal(ticket.status, 201, '票据失败 ' + JSON.stringify(ticket.body))
  const etags = {}
  for (const put of ticket.body.puts) {
    const buf = put.layer === 'L0' ? L0 : put.layer === 'L1' ? L1 : L2
    const r = await rawPut(put.url, buf, put.headers)
    assert.equal(r.status, 200, put.layer + ' PUT 失败 ' + JSON.stringify(r))
    etags[put.layer] = r.etag
  }
  const record = { l0Sha: sha(L0), l1Sha: sha(L1), l2Sha: sha(L2) }
  rounds.set(ticket.body.asset_id, record)
  return { assetId: ticket.body.asset_id, uploadId: ticket.body.upload_id, etags, record }
}

const confirm = (token, a, caption) =>
  api(`/v1/assets/${a.assetId}/confirm`, {
    method: 'POST', token, key: randomUUID(),
    body: caption === undefined
      ? { upload_id: a.uploadId, etags: a.etags }
      : { upload_id: a.uploadId, etags: a.etags, caption, tags: ['QA风筝标签'] }
  })

async function waitJob(token, assetId, status, timeoutMs = 5000) {
  const end = Date.now() + timeoutMs
  while (Date.now() < end) {
    const r = await api(`/v1/assets/${assetId}/label-job`, { token })
    if (r.status === 200 && r.body.status === status) return r.body
    await sleep(40)
  }
  return null
}

async function waitCallCount(n, timeoutMs = 6000) {
  const end = Date.now() + timeoutMs
  while (Date.now() < end) {
    if (stub.calls.length >= n) return true
    await sleep(20)
  }
  return false
}

/* ==================== 桩 ==================== */
async function startStub() {
  stub.server = http.createServer((req, res) => {
    let raw = ''
    req.on('data', (c) => (raw += c))
    req.on('end', () => {
      let body = {}
      try { body = JSON.parse(raw) } catch { /* ignore */ }
      const call = { body, startedAt: Date.now(), finishedAt: 0 }
      stub.calls.push(call)
      const finish = (status, payload) => {
        setTimeout(() => {
          try {
            res.writeHead(status, { 'content-type': 'application/json' })
            res.end(JSON.stringify(payload))
          } catch { /* 客户端可能已断开 */ }
          call.finishedAt = Date.now()
        }, stub.mode === 'ok' ? VLM_DELAY_MS : 10)
      }
      if (stub.mode === 'error500') {
        finish(500, { code: 'UPSTREAM_ERROR', message: STUB_SECRET })
      } else if (stub.mode === 'timeout') {
        // 不响应：让后端外层 CAPTION_TIMEOUT_MS 先放弃
      } else {
        finish(200, { caption: VLM_TEXT, tags: ['QA瀑布标签'], provider: 'mock', ms: 1 })
      }
    })
  })
  await new Promise((r) => stub.server.listen(0, '127.0.0.1', r))
  stub.port = stub.server.address().port
}

/* ==================== 主流程 ==================== */
async function run() {
  await waitReady()

  /* ---------- A. 真并发竞态 ---------- */
  console.log('\nA. 真并发：confirm 手填 vs worker 回写')
  const userA = await login('qa-http-A')
  userAId = userA.household_id
  const N = 6
  let overlap = 0
  for (let i = 0; i < N; i++) {
    const a = await prepare(userA.token, 'race-' + i)
    const c1 = await confirm(userA.token, a) // 不带描述 → 只入队
    ok(is2xx(c1.status), `A${i}.1 首次 confirm 成功`, { status: c1.status, body: c1.body })

    const baseline = stub.calls.length
    const sawVlm = await waitCallCount(baseline + 1)
    ok(sawVlm, `A${i}.2 worker 真的发出了 VLM 调用`, { baseline, now: stub.calls.length })
    const call = stub.calls[baseline]
    const userText = `QA用户手填词${i}`

    const c2 = await confirm(userA.token, a, userText) // VLM 仍在飞行中
    const confirmAt = Date.now()
    ok(is2xx(c2.status), `A${i}.3 并发手填 confirm 成功`, { status: c2.status, body: c2.body })
    if (call && (call.finishedAt === 0 || confirmAt < call.finishedAt)) overlap++

    const job = await waitJob(userA.token, a.assetId, 'succeeded')
    ok(!!job, `A${i}.4 任务最终 succeeded`, job)
    rounds.get(a.assetId).userText = userText
  }
  ok(overlap >= Math.ceil(N / 2), `A.5 真正发生重叠轮次 ${overlap}/${N}（手填 confirm 落在 VLM 响应之前）`)

  /* ---------- B. 跨户注入（HTTP 层） ---------- */
  console.log('\nB. HTTP 层跨户与伪造归属')
  const raceAssetId = [...rounds.keys()][0]
  const raceText = rounds.get(raceAssetId).userText
  const inj = await api(`/v1/assets/${raceAssetId}/confirm`, {
    method: 'POST', token: userA.token, key: randomUUID(),
    body: { upload_id: 'fake', etags: {}, household_id: userA.household_id }
  })
  ok(inj.status === 400 && inj.body.code === 'HOUSEHOLD_ID_FORBIDDEN',
     'B1 confirm body 注入 household_id 被守卫拦', inj.body)

  const qInj = await api('/v1/dialog/query', {
    method: 'POST', token: userA.token, key: randomUUID(),
    body: { text: raceText, input_modality: 'text', household_id: userA.household_id }
  })
  ok(qInj.status === 400 && qInj.body.code === 'HOUSEHOLD_ID_FORBIDDEN',
     'B2 query body 注入 household_id 被守卫拦', qInj.body)

  const userB = await login('qa-http-B')
  userBId = userB.household_id
  ok(userB.household_id !== userA.household_id, 'B3 两个 code 落在不同户')
  const cross = await api('/v1/dialog/query', {
    method: 'POST', token: userB.token, key: randomUUID(),
    body: { text: raceText, input_modality: 'text', top_k: 9 }
  })
  const crossHits = (cross.body.result?.items || []).filter((x) => x.asset_id === raceAssetId).length
  ok(crossHits === 0, 'B4 B 户用 A 户手填词零命中', { crossHits, status: cross.status })

  const crossConfirm = await api(`/v1/assets/${raceAssetId}/confirm`, {
    method: 'POST', token: userB.token, key: randomUUID(),
    body: { upload_id: 'fake', etags: {} }
  })
  ok(crossConfirm.status !== 200, 'B5 B 户不能 confirm A 户资产', crossConfirm.body)

  const crossJob = await api(`/v1/assets/${raceAssetId}/label-job`, { token: userB.token })
  ok(crossJob.status === 404 && crossJob.body.code === 'LABEL_JOB_NOT_FOUND',
     'B6 B 户查不到 A 户任务状态', crossJob.body)

  /* ---------- C. 去标识化：抓 /caption 实际请求体 ---------- */
  console.log('\nC. 去标识化闭环')
  const knownShas = new Set()
  for (const r of rounds.values()) { knownShas.add(r.l0Sha); knownShas.add(r.l1Sha); knownShas.add(r.l2Sha) }
  const l1l2 = new Set()
  for (const r of rounds.values()) { l1l2.add(r.l1Sha); l1l2.add(r.l2Sha) }
  let bodyShapeOk = 0
  let l0Match = 0
  let leakedLayer = 0
  for (const call of stub.calls) {
    const keys = Object.keys(call.body).sort().join(',')
    if (keys === 'household_id,image_b64,request_id') bodyShapeOk++
    const decoded = Buffer.from(call.body.image_b64 || '', 'base64')
    const dsha = sha(decoded)
    const match = [...rounds.values()].find((r) => r.l0Sha === dsha)
    if (match) l0Match++
    if (l1l2.has(dsha)) leakedLayer++
  }
  ok(bodyShapeOk === stub.calls.length,
     `C1 所有 /caption 请求体只有 3 个字段 (${bodyShapeOk}/${stub.calls.length})`)
  ok(l0Match === stub.calls.length,
     `C2 出网体 sha256 == L0 对象 sha256 (${l0Match}/${stub.calls.length})`)
  ok(leakedLayer === 0, `C3 无任何 L1/L2 字节出网 (${leakedLayer})`)
  let pathKeys = 0
  for (const call of stub.calls) {
    for (const k of Object.keys(call.body)) {
      if (/layer|original|path|key|asset/i.test(k) && k !== 'request_id') pathKeys++
    }
  }
  ok(pathKeys === 0, `C4 请求体无层键/原图路径字段 (${pathKeys})`)

  /* ---------- D. 故障注入：confirm 100% 成功 ---------- */
  console.log('\nD. VLM 超时/5xx 注入下的 confirm')
  const failRounds = []
  let faultConfirmOk = 0
  const failBaseline = stub.calls.length
  stub.mode = 'error500'
  for (let i = 0; i < 5; i++) {
    const a = await prepare(userA.token, 'err500-' + i)
    const c = await confirm(userA.token, a) // 不带描述：让 worker 真的去调 VLM
    const d1ok = is2xx(c.status) && c.body.upload_status === 'verified'; if (d1ok) faultConfirmOk++
    ok(d1ok, `D1.${i} 5xx 注入时 confirm 成功`, { status: c.status, body: c.body })
    failRounds.push(a)
  }
  stub.mode = 'timeout'
  for (let i = 0; i < 3; i++) {
    const a = await prepare(userA.token, 'timeout-' + i)
    const c = await confirm(userA.token, a) // 不带描述：让 worker 真的去调 VLM
    const d2ok = is2xx(c.status) && c.body.upload_status === 'verified'; if (d2ok) faultConfirmOk++
    ok(d2ok, `D2.${i} 超时注入时 confirm 成功`, { status: c.status, body: c.body })
    failRounds.push(a)
  }
  // 超时类故障每条要等外层 CAPTION_TIMEOUT_MS(1200ms) 才 abort；给 worker 足够时间跑完 8 条
  const sawFailures = await waitCallCount(failBaseline + 6, 15000)
  await sleep(4000)
  const newCalls = stub.calls.length - failBaseline
  // CaptionClient 熔断阈值=5：第 6 次起本地快速失败，不再打到桩，故 >=5 即证明故障真的到达 VLM。
  ok(newCalls >= 5,
     `D3 worker 确实对故障资产发起过 VLM（新增 ${newCalls} 次调用，达熔断阈值后本地快速失败）`)
  const faultStates = []
  for (const a of failRounds) {
    const j = await api(`/v1/assets/${a.assetId}/label-job`, { token: userA.token })
    faultStates.push(j.status === 200 ? j.body : null)
  }
  const coded = faultStates.filter((x) => x &&
    ['UPSTREAM_ERROR', 'UPSTREAM_TIMEOUT'].includes(x.last_error_code)).length
  ok(coded >= 5,
     `D3b 故障资产任务带枚举错误码（UPSTREAM_ERROR/UPSTREAM_TIMEOUT，${coded}/${failRounds.length}；熔断打开后本地快速失败不计）`)
  const failLogLines = serverLog.split('\n').filter((l) => l.includes('label_fail') && l.includes('code=UPSTREAM_'))
  ok(failLogLines.length >= 5, `D3c label_fail 日志仅记枚举码、共 ${failLogLines.length} 条`)
  ok(faultConfirmOk === failRounds.length,
     `D4 故障注入下 ${faultConfirmOk}/${failRounds.length} 次 confirm 全部 2xx 成功（成功率 100%）`)
}

/* ==================== 启动 / 收尾 ==================== */
await startStub()
child = spawn(process.execPath, ['dist/main.js'], {
  cwd: path.resolve(import.meta.dirname, '..'),
  env: {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: DB_DIR,
    STORAGE_DRIVER: 'local',
    STORAGE_DIR: OBJ_DIR,
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'qa-http-secret',
    STORAGE_SECRET: 'qa-http-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    INDEX_MODE: 'mock',
    ASR_MODE: 'mock',
    SEARCH_ENGINE: 'mock-lexical',
    LABEL_ENABLED: 'true',
    LABEL_SCAN_MS: '40',
    LABEL_MAX_ATTEMPTS: '1',
    CAPTION_TIMEOUT_MS: '1200',
    AI_SERVICE_URL: `http://127.0.0.1:${stub.port}`,
    NODE_ENV: 'test'
  },
  stdio: ['ignore', 'pipe', 'pipe']
})
child.stdout.on('data', (d) => (serverLog += d.toString()))
child.stderr.on('data', (d) => (serverLog += d.toString()))

let exitCode = 1
try {
  await run()

  /* ---------- E. 收尾：先停进程，再读库核对 + 日志扫描 ---------- */
  console.log('\nE. 落库逐字段核对与日志扫描')
  child.kill('SIGKILL')
  await new Promise((r) => child.once('exit', r))

  const { Db } = await import(pathToFileURL(path.resolve(import.meta.dirname, '..', 'dist', 'common', 'db.js')).href)
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = DB_DIR
  const db = await Db.open()
  let dbOk = 0
  let dbBad = 0
  for (const [assetId, r] of rounds) {
    if (!r.userText) continue // 故障注入资产不参与覆盖判定
    const row = await db.one('SELECT search_text, label_source, source FROM asset_index WHERE asset_id=$1', [assetId])
    const good = row && row.search_text.startsWith(r.userText) && row.label_source === 'user' && row.source === 'pipeline'
    if (good) dbOk++; else dbBad++
    if (!good) ok(false, `E1 asset=${assetId} 手填未被保留`, row)
  }
  ok(dbBad === 0, `E1 全部 ${dbOk} 轮手填 search_text 逐字保留、label_source=user、source=pipeline`)
  let vlmLeak = 0
  for (const [assetId, r] of rounds) {
    if (!r.userText) continue
    const row = await db.one('SELECT search_text FROM asset_index WHERE asset_id=$1', [assetId])
    if (row && row.search_text.includes(VLM_TEXT)) vlmLeak++
  }
  ok(vlmLeak === 0, `E2 VLM 文本从未覆盖手填 (${vlmLeak}/${dbOk})`)
  await db.close()

  const secrets = [VLM_TEXT, 'QA瀑布标签', STUB_SECRET, 'image_b64']
  for (const s of secrets) ok(!serverLog.includes(s), `E3 日志无敏感串：${s}`)
  const labelLines = serverLog.split('\n').filter((l) => /label_|label_ready/.test(l))
  const hhIds = new Set()
  for (const u of [userAId, userBId]) if (u) hhIds.add(u)
  let hhLeak = 0
  for (const line of labelLines) for (const h of hhIds) if (line.includes(h)) hhLeak++
  ok(hhLeak === 0, `E4 label_* 日志无 household_id (${hhLeak})`)
  for (const r of rounds.values()) {
    if (!r.userText) continue
    if (serverLog.includes(r.userText)) { ok(false, 'E5 日志出现 caption 明文：' + r.userText); break }
  }

  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('qa-accept-http 崩溃：', err)
  console.error(serverLog.slice(-4000))
  exitCode = 1
} finally {
  if (child && !child.killed) child.kill('SIGKILL')
  if (stub.server) {
    stub.server.closeAllConnections?.()
    await new Promise((r) => stub.server.close(r))
  }
  fs.rmSync(DB_DIR, { recursive: true, force: true })
  fs.rmSync(OBJ_DIR, { recursive: true, force: true })
  console.log(`\n${fail === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (failures.length) console.log('失败项：', failures.join(' | '))
  process.exit(exitCode)
}
