/**
 * fetch_fixtures.mjs — 用真实后端生成协议样本（不需要硬件）
 *
 * 做的事：起一个真后端 → 走完 登录/配对/上传/下发/取命令/换凭证/解绑 →
 * 把每一步的**原始响应字节**原样落盘到 fixtures/。
 *
 * 为什么不用手写 JSON：手写的样本只能证明"解析器能读懂我编的格式"。
 * 用真实字节，后端改字段时 t_fixture 会立刻红——这才是契约测试。
 *
 * 前置：backend 已构建（cd backend && npm run build）
 * 用法：node firmware/test/host/fetch_fixtures.mjs
 */
import { spawn } from 'node:child_process'
import { createHash, randomUUID } from 'node:crypto'
import fs from 'node:fs'
import path from 'node:path'
import os from 'node:os'

const HERE = import.meta.dirname
const ROOT = path.resolve(HERE, '../../..')
const BACKEND = path.join(ROOT, 'backend')
const FIXTURES = path.join(HERE, 'fixtures')
const PORT = Number(process.env.FIXTURE_PORT || 8137)
const BASE = `http://127.0.0.1:${PORT}`
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-fixtures-'))

if (!fs.existsSync(path.join(BACKEND, 'dist/main.js'))) {
  console.error('缺少 backend/dist/main.js，先执行：cd backend && npm run build')
  process.exit(1)
}

function fakeLayer(tag) {
  // 只要求"有字节"，服务端不校验 JPEG 结构
  return Buffer.concat([Buffer.from([0xff, 0xd8, 0xff, 0xe0]), Buffer.alloc(2048, tag.charCodeAt(0) & 0xff)])
}

async function raw(p, { method = 'GET', token, device, body, key } = {}) {
  const headers = {}
  if (token) headers.authorization = `Bearer ${token}`
  if (device) headers.authorization = `Device ${device}`
  if (key) headers['idempotency-key'] = key
  if (body !== undefined) headers['content-type'] = 'application/json'
  const res = await fetch(BASE + p, {
    method,
    headers,
    body: body === undefined ? undefined : JSON.stringify(body)
  })
  const text = await res.text()
  return { status: res.status, text, json: text ? JSON.parse(text) : null }
}

function save(name, text) {
  fs.writeFileSync(path.join(FIXTURES, name), text.endsWith('\n') ? text : text + '\n')
}

/* ---------------------------------------------------------------------------
 * 语音上行（二进制 POST，不是 JSON）
 *
 * 与 e2e.mjs 的 makeWav/voiceQuery 同一套逻辑：WAV 头逐字段写死，
 * 后端 parseWav() 严格校验（RIFF/WAVE、PCM、mono、16000、16bit、200ms..10500ms）。
 * 这里落盘的是**原样响应字节**，供 host 的 t_voice_query.c 吃 ——
 * 唯一能抓到"后端改字段名"的机制。
 * ------------------------------------------------------------------------- */
function makeWav(durationMs) {
  const sampleRate = 16000
  const pcmBytes = Math.round((sampleRate * 2 * durationMs) / 1000)
  const buf = Buffer.alloc(44 + pcmBytes)
  buf.write('RIFF', 0, 'latin1')
  buf.writeUInt32LE(36 + pcmBytes, 4)
  buf.write('WAVE', 8, 'latin1')
  buf.write('fmt ', 12, 'latin1')
  buf.writeUInt32LE(16, 16)
  buf.writeUInt16LE(1, 20) // PCM
  buf.writeUInt16LE(1, 22) // mono
  buf.writeUInt32LE(sampleRate, 24)
  buf.writeUInt32LE(sampleRate * 2, 28) // byteRate
  buf.writeUInt16LE(2, 32) // blockAlign
  buf.writeUInt16LE(16, 34) // bits
  buf.write('data', 36, 'latin1')
  buf.writeUInt32LE(pcmBytes, 40)
  return { buf, durationMs, pcmBytes }
}

/**
 * 打一次 `POST /v1/devices/voice/query`。
 *
 * 不能用上面的 raw()：那里会把 body JSON.stringify（二进制被写成一段 JSON 文本，
 * 后端会按 WAV 解析失败，而且失败原因看起来像「设备发了垃圾」）。
 * `mockTranscript` 用 `undefined` 表示「不覆盖」，`''` 表示「用户没说话」——
 * 两者语义完全不同，判断用 `!== undefined` 而不是真值判断。
 */
async function voiceQuery(deviceToken, wavBuf, opts = {}) {
  const headers = {
    'content-type': opts.contentType || 'audio/wav',
    authorization: 'Device ' + deviceToken
  }
  if (opts.key) headers['idempotency-key'] = opts.key
  if (opts.audioMs !== undefined) headers['x-audio-ms'] = String(opts.audioMs)
  // 头值域是 ByteString（0-255），中文必须先百分号编码，否则 fetch 在客户端就抛
  if (opts.mockTranscript !== undefined) headers['x-mock-transcript'] = encodeURIComponent(opts.mockTranscript)
  const res = await fetch(BASE + '/v1/devices/voice/query', { method: 'POST', headers, body: wavBuf })
  const text = await res.text()
  return { status: res.status, text }
}

async function waitHealthy(deadlineMs = 30000) {
  const until = Date.now() + deadlineMs
  while (Date.now() < until) {
    try {
      const res = await fetch(`${BASE}/healthz`)
      if (res.ok) return
    } catch {
      /* 还没起来 */
    }
    await new Promise((r) => setTimeout(r, 200))
  }
  throw new Error('后端 30s 内未就绪')
}

const server = spawn(process.execPath, ['dist/main.js'], {
  cwd: BACKEND,
  env: {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: 'memory://',
    STORAGE_DRIVER: 'local',
    STORAGE_DIR,
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'fixture-secret',
    STORAGE_SECRET: 'fixture-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    INDEX_MODE: 'mock',
    NODE_ENV: 'test'
  },
  stdio: ['ignore', 'pipe', 'pipe']
})

let log = ''
server.stdout.on('data', (d) => (log += d.toString()))
server.stderr.on('data', (d) => (log += d.toString()))

try {
  fs.mkdirSync(FIXTURES, { recursive: true })
  await waitHealthy()

  const login = await raw('/v1/auth/wechat/login', { method: 'POST', body: { code: 'fixture-user' } })
  const token = login.json.token

  const cc = await raw('/v1/devices/claim-code', { method: 'POST', token, body: {} })
  const claim = await raw('/v1/devices/claim', {
    method: 'POST',
    body: { code: cc.json.code, sn: 'SN-FIXTURE-1', fw: 'v0.1.0', name: '样本相框' }
  })
  save('claim.json', JSON.stringify(claim.json))
  const deviceId = claim.json.device_id
  const deviceToken = claim.json.token

  /*
   * 同码同 SN 重放（设备发出 claim 但响应在途中丢失）：
   * 这是配对的常态而不是例外，两种响应字节都要落盘，分类规则才有真实样本可测。
   */
  const replay = await raw('/v1/devices/claim', {
    method: 'POST',
    body: { code: cc.json.code, sn: 'SN-FIXTURE-1' }
  })
  save('claim_replay.json', replay.text)
  const deviceSecret = replay.json.device_secret

  /* 换一台 SN 拿同一个码 → 409 CLAIM_CODE_USED */
  const stolen = await raw('/v1/devices/claim', {
    method: 'POST',
    body: { code: cc.json.code, sn: 'SN-INTRUDER' }
  })
  save('error_claim_used.json', stolen.text)

  /* 不存在的码 → 404 CLAIM_CODE_NOT_FOUND */
  const bogus = await raw('/v1/devices/claim', {
    method: 'POST',
    body: { code: '000000', sn: 'SN-FIXTURE-1' }
  })
  save('error_claim_not_found.json', bogus.text)

  /* 上传一张（三层）并 confirm，才有可下发的资产 */
  const L0 = fakeLayer('L0')
  const L1 = fakeLayer('L1')
  const L2 = fakeLayer('L2')
  const sha = createHash('sha256').update(Buffer.concat([L0, L1, L2])).digest('hex')
  const ticket = await raw('/v1/uploads/tickets', {
    method: 'POST',
    token,
    body: {
      filename: 'fixture.jpg',
      content_sha256: sha,
      bytes: L0.length + L1.length + L2.length,
      captured_at: '2026-11-16T01:00:00Z',
      layers: [
        { layer: 'L0', width: 1024, height: 614 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ]
    }
  })
  save('ticket.json', JSON.stringify(ticket.json))

  const payloads = { L0, L1, L2 }
  const etags = {}
  for (const put of ticket.json.puts) {
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: payloads[put.layer] })
    if (res.status !== 200) throw new Error(`${put.layer} PUT 失败 ${res.status}`)
    etags[put.layer] = res.headers.get('etag')
  }
  const assetId = ticket.json.asset_id
  await raw(`/v1/assets/${assetId}/confirm`, {
    method: 'POST',
    token,
    body: {
      upload_id: ticket.json.upload_id,
      etags,
      /*
       * 带真实标签，而不是依赖 demoTextFor(sha) 的哈希桶：
       * 样本文件叫 voice_query_matched.json，就必须**稳定**是 matched。
       * 哈希桶随 sha 变，一旦落不到「海边」桶，t_voice_query.c 的
       * 「真实 matched → VQR_MATCHED」断言会红，而红的原因与固件解析无关。
       */
      caption: '去年 海边 沙滩 度假 落日',
      tags: ['海边', '度假']
    }
  })

  /* ---------------- 语音上行（4 个真实样本） ----------------
   * matched 要求"库里有一张照片"，所以排在 confirm 之后。
   * not_found 要求"一个没有照片的家庭"，所以要另开一个空户（见下）。 */
  const VOICE_TEXT = '找一下去年在海边拍的照片'
  const wav = makeWav(3000)

  const matched = await voiceQuery(deviceToken, wav.buf, {
    key: 'fixture-voice-matched',
    audioMs: wav.durationMs,
    mockTranscript: VOICE_TEXT
  })
  if (matched.status !== 200) throw new Error(`voice matched 失败 ${matched.status}`)
  save('voice_query_matched.json', matched.text)

  const asrEmpty = await voiceQuery(deviceToken, wav.buf, {
    key: 'fixture-voice-asr-empty',
    audioMs: wav.durationMs,
    mockTranscript: '' /* 合法输入：用户没说话 */
  })
  if (asrEmpty.status !== 200) throw new Error(`voice asr_empty 失败 ${asrEmpty.status}`)
  save('voice_query_asr_empty.json', asrEmpty.text)

  /* 413：业务上限 327680B（320KiB ≈ 10s），11s 的包必须被挡 */
  const big = makeWav(11000)
  const tooBig = await voiceQuery(deviceToken, big.buf, {
    key: 'fixture-voice-big',
    audioMs: big.durationMs
  })
  if (tooBig.status !== 413) throw new Error(`voice 413 失败 ${tooBig.status}`)
  save('voice_query_413.json', tooBig.text)

  /* not_found：空户（没有任何资产） */
  const emptyLogin = await raw('/v1/auth/wechat/login', { method: 'POST', body: { code: 'fixture-voice-empty' } })
  const emptyCc = await raw('/v1/devices/claim-code', { method: 'POST', token: emptyLogin.json.token, body: {} })
  const emptyClaim = await raw('/v1/devices/claim', {
    method: 'POST',
    body: { code: emptyCc.json.code, sn: 'SN-FIXTURE-VOICE-EMPTY', name: '空户相框' }
  })
  const notFound = await voiceQuery(emptyClaim.json.token, wav.buf, {
    key: 'fixture-voice-nf',
    audioMs: wav.durationMs,
    mockTranscript: VOICE_TEXT
  })
  if (notFound.status !== 200) throw new Error(`voice not_found 失败 ${notFound.status}`)
  save('voice_query_not_found.json', notFound.text)

  /* 下发 → 设备取命令 */
  const disp = await raw(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    body: { asset_id: assetId, display_policy: 'single' }
  })
  save('display_202.json', JSON.stringify(disp.json))
  const commandId = disp.json.command_id

  const pending = await raw('/v1/devices/pending', { device: deviceToken })
  save('pending.json', pending.text)
  if (pending.status !== 200) throw new Error(`pending 失败 ${pending.status}`)

  const dl = await raw(`/v1/assets/${assetId}/download-url?layer=L1`, { device: deviceToken })
  save('download_url.json', JSON.stringify(dl.json))

  const ack = await raw(`/v1/devices/pending/${commandId}/ack`, { method: 'POST', device: deviceToken, body: {} })
  save('ack.json', JSON.stringify(ack.json))

  const pendingEmpty = await raw('/v1/devices/pending', { device: deviceToken })
  save('pending_empty.json', pendingEmpty.text)

  const rotated = await raw('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: deviceSecret }
  })
  save('token.json', JSON.stringify(rotated.json))

  /*
   * OTA 清单：先发一个包，再以设备身份取一次。
   *
   * 落盘的是**原样字节**，其中包括本机的 http 地址。固件侧正好用这份原样样本
   * 证明一件事：明文 URL 会被拒绝。想测「字段名对不对」的用例会先把协议改成
   * https 再解析（本机没有 TLS），其余每个字节都来自后端。
   */
  const fwImg = fakeLayer('FW')
  const fwSha = createHash('sha256').update(fwImg).digest('hex')
  const rel = await raw('/dev/ota/releases', {
    method: 'POST',
    body: { version_code: 900, version: '9.0.0', size: fwImg.length, sha256: fwSha, notes: 'fixture' }
  })
  const putFw = await fetch(rel.json.upload.url, {
    method: 'PUT',
    headers: rel.json.upload.headers,
    body: fwImg
  })
  if (putFw.status !== 200) throw new Error(`固件 PUT 失败 ${putFw.status}`)
  await raw(`/dev/ota/releases/${rel.json.release_id}/publish`, {
    method: 'POST',
    body: { rollout_pct: 100 }
  })
  const ota = await raw('/v1/ota/manifest?version_code=1&version=0.1.0', { device: rotated.json.token })
  if (ota.status !== 200) throw new Error(`manifest 失败 ${ota.status}`)
  save('ota_manifest.json', ota.text)

  /* 解绑后取命令 → 真实错误体 */
  await raw(`/v1/devices/${deviceId}/unbind`, { method: 'POST', token, body: {} })
  const gone = await raw('/v1/devices/pending', { device: rotated.json.token })
  save('error_unbound.json', gone.text)
  console.log('fixtures 已生成：', FIXTURES)
  for (const f of fs.readdirSync(FIXTURES).sort()) {
    console.log('  ', f, fs.statSync(path.join(FIXTURES, f)).size, 'B')
  }
} catch (err) {
  console.error('生成 fixture 失败：', err)
  console.error(log.slice(-3000))
  process.exitCode = 1
} finally {
  server.kill('SIGKILL')
  fs.rmSync(STORAGE_DIR, { recursive: true, force: true })
}
