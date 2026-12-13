/**
 * e2e.mjs — 后端最小切片端到端验收
 *
 * 不依赖 Docker / Postgres：DB_DRIVER=pglite（进程内 Postgres）+ STORAGE_DRIVER=local（磁盘）。
 * 覆盖：登录建档 → 配对 → 票据/三层 PUT/confirm → 去重 → 检索 → 列表与取图 →
 *       命令下发 → 设备拉取/ack → 幂等 → 越权与签名反例。
 */
import { spawn } from 'node:child_process'
import { createHash, randomUUID } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const PORT = Number(process.env.E2E_PORT || 8123)
const BASE = `http://127.0.0.1:${PORT}`
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-obj-'))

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
const eq = (a, b, name) => ok(JSON.stringify(a) === JSON.stringify(b), name, { got: a, want: b })

async function api(p, opts = {}) {
  const headers = { 'content-type': 'application/json' }
  if (opts.token) headers.authorization = 'Bearer ' + opts.token
  if (opts.device) headers.authorization = 'Device ' + opts.device
  if (opts.key) headers['idempotency-key'] = opts.key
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
  return { status: res.status, body, headers: res.headers }
}

/** 造一张「照片」：只要字节可复现即可，内容不是真 JPEG（本切片不解码） */
function fakeImage(seed, size = 2048) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i++) buf[i] = h[i % h.length] ^ (i & 0xff)
  return buf
}

/**
 * 直传对象存储。不能用 api()：那里会把 body JSON.stringify，
 * 二进制会被写成一段 JSON 文本，而签名校验只看 Content-Type —— 传上去的是错的字节
 * 却能过签名（这正是 storage.ts 头注释里说的那个坑）。
 */
async function rawPut(url, buf, contentType = 'application/octet-stream') {
  const res = await fetch(url, { method: 'PUT', headers: { 'content-type': contentType }, body: buf })
  let body = null
  try {
    body = await res.json()
  } catch {
    body = null
  }
  return { status: res.status, body, headers: res.headers }
}

async function waitReady() {
  for (let i = 0; i < 100; i++) {
    try {
      const res = await fetch(BASE + '/healthz')
      if (res.ok) return await res.json()
    } catch {
      /* 还没起来 */
    }
    await new Promise((r) => setTimeout(r, 200))
  }
  throw new Error('服务未在 20s 内就绪')
}

/**
 * 造一段**合规**的 WAV：16kHz / 16bit / mono，内容全 0（静音）。
 *
 * 为什么在这里手写而不是引入一个 wav 库：这段字节恰好是设备的产物样本 ——
 * 头 44B + PCM。手写它才能把「16bit 单声道」这件事写死在测试里；一旦有人把
 * 后端契约改成 8bit 或立体声，这里会立刻失败，而用库生成的话会悄悄跟着变。
 *
 * `durationMs` 决定 data 长度：16000Hz × 2B × 1ch = 32000B/s。
 */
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
 * 不能用 api()：那里会把 body JSON.stringify（二进制被写成一段 JSON 文本，
 * 后端会按 WAV 解析失败，而且失败原因看起来像「设备发了垃圾」）。
 * `mockTranscript` 用 `undefined` 表示「不覆盖」，`''` 表示「用户没说话」——
 * 两者语义完全不同，所以判断用 `!== undefined` 而不是真值判断。
 */
async function voiceQuery(deviceToken, wavBuf, opts = {}) {
  const headers = {
    'content-type': opts.contentType || 'audio/wav',
    authorization: 'Device ' + deviceToken
  }
  if (opts.key) headers['idempotency-key'] = opts.key
  if (opts.audioMs !== undefined) headers['x-audio-ms'] = String(opts.audioMs)
  // 头值域是 ByteString（0-255），中文必须先百分号编码，否则 fetch 在客户端就抛
  // `Cannot convert argument to a ByteString` —— 后端按 decodeURIComponent 解回
  if (opts.mockTranscript !== undefined) headers['x-mock-transcript'] = encodeURIComponent(opts.mockTranscript)
  const res = await fetch(BASE + '/v1/devices/voice/query', {
    method: 'POST',
    headers,
    body: wavBuf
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

async function run() {
  /* ---------- 1. 健康检查 ---------- */
  const health = await waitReady()
  ok(health.ok === true, '1.1 /healthz 可用')
  ok(health.db === 'pglite', '1.2 使用 pglite 驱动', health.db)
  ok(!!health.time, '1.3 数据库可查询')

  /* ---------- 2. 登录建档 ---------- */
  const login = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'e2e-code-1' } })
  ok(login.status === 200 || login.status === 201, '2.1 code 换会话成功', login.status)
  const token = login.body.token
  ok(!!token && !!login.body.refresh_token, '2.2 返回会话与刷新令牌')
  ok(login.body.expires_in === 1800, '2.3 expires_in 与契约一致', login.body.expires_in)

  const again = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'e2e-code-1' } })
  eq(again.body.household_id, login.body.household_id, '2.4 同一 code 重复登录落在同一家庭')

  const refreshed = await api('/v1/auth/refresh', { method: 'POST', body: { refresh_token: login.body.refresh_token } })
  ok(!!refreshed.body.token, '2.5 刷新令牌可换新会话')

  /* ---------- 3. 未绑定时 households/me ---------- */
  const hh0 = await api('/v1/households/me', { token })
  eq(hh0.body.devices, [], '3.1 新家庭没有设备')
  // 多身份并存后默认家庭名必须可区分：我的家·<MMDD>-<户号前4位>（与迁移 backfill 同格式）
  ok(/^我的家·\d{4}-[0-9a-f]{4}$/.test(hh0.body.name || ''), '3.2 家庭名默认值可区分', hh0.body.name)

  /* ---------- 4. 配对码与设备绑定 ---------- */
  const cc = await api('/v1/devices/claim-code', { method: 'POST', token, body: {} })
  ok(/^\d{6}$/.test(cc.body.code || ''), '4.1 配对码是 6 位数字', cc.body.code)
  ok(cc.body.expires_in === 600, '4.2 配对码 TTL 10min')

  const claim = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: cc.body.code, sn: 'SN-E2E-1', fw: 'v0.1.0', name: '客厅相框' }
  })
  ok(claim.status === 200, '4.3 设备凭码绑定成功', claim.status)
  const deviceId = claim.body.device_id
  const deviceToken = claim.body.token
  ok(!!deviceId && !!deviceToken, '4.4 返回 device_id 与设备令牌')

  /*
   * 4.5~4.12 配对码重放：设备发出 claim 后响应在途中丢失是常态（Wi-Fi 刚连上、
   * 老人拔了电、云端恰好重启）。若第二次同码同 SN 直接 409，结果是码被消费、
   * 设备没凭据，用户只能回手机重生成一次码 —— 一个动作变成两个流程。
   */
  const replay = await api('/v1/devices/claim', { method: 'POST', body: { code: cc.body.code, sn: 'SN-E2E-1' } })
  eq(replay.status, 200, '4.5 同码同 SN 重放被接受')
  eq(replay.body.replayed, true, '4.6 重放被显式标记')
  eq(replay.body.device_id, deviceId, '4.7 重放不新建第二台设备')
  ok(
    !!replay.body.device_secret && replay.body.device_secret !== claim.body.device_secret,
    '4.8 重放下发新凭据（旧的没送达，直接作废）',
    { same: replay.body.device_secret === claim.body.device_secret }
  )
  /* 这里刻意不调 /v1/devices/token 验证旧凭据失效：换令牌会刷新 last_seen_at，
     而 9.3 还要验「离线也受理命令」的语义。旧凭据的失效放到 13.2 验。 */

  const stolen = await api('/v1/devices/claim', { method: 'POST', body: { code: cc.body.code, sn: 'SN-OTHER' } })
  eq(stolen.status, 409, '4.9 换一台 SN 拿同一个码进来被拒')
  eq(stolen.body.code, 'CLAIM_CODE_USED', '4.10 错误码区分「已使用」')

  const hh1 = await api('/v1/households/me', { token })
  eq(hh1.body.devices.length, 1, '4.11 家庭下有 1 台设备（重放没有产生第二台）')
  eq(hh1.body.devices[0].online, false, '4.12 设备尚未心跳 → 离线')
  eq(hh1.body.devices[0].name, '客厅相框', '4.13 设备名来自绑定请求')
  /*
   * 4.14 摘要必须带 SN：绑定页只有拿到它，才能确认「云端这台」=「手上这台」。
   * 之前漏查这一列，导致已绑定自己账号的相框被误判成「绑了别的账号」，且不可重试。
   */
  eq(hh1.body.devices[0].sn, 'SN-E2E-1', '4.14 摘要返回设备 SN')

  /* ---------- 5. 票据 → 三层 PUT → confirm ---------- */
  const L0 = fakeImage('L0', 3000)
  const L1 = fakeImage('L1', 2000)
  const L2 = fakeImage('L2', 900)
  const sha = createHash('sha256').update(Buffer.concat([L0, L1, L2])).digest('hex')

  const ticketBody = {
    filename: 'e2e.jpg',
    content_sha256: sha,
    bytes: L0.length + L1.length + L2.length,
    captured_at: '2025-08-11T10:22:31Z',
    layers: [
      { layer: 'L0', width: 1024, height: 768 },
      { layer: 'L1', width: 800, height: 480 },
      { layer: 'L2', width: 320, height: 192 }
    ]
  }
  const ticket = await api('/v1/uploads/tickets', { method: 'POST', token, body: ticketBody })
  ok(ticket.status === 201 || ticket.status === 200, '5.1 申请票据成功', ticket.status)
  eq(ticket.body.deduped, false, '5.2 首次上传不去重')
  eq(ticket.body.puts.length, 3, '5.3 下发三层 PUT')

  const etags = {}
  for (const put of ticket.body.puts) {
    const bytes = put.layer === 'L0' ? L0 : put.layer === 'L1' ? L1 : L2
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: bytes })
    ok(res.status === 200, `5.4 ${put.layer} 层 PUT 成功`, res.status)
    etags[put.layer] = res.headers.get('etag')
  }
  ok(Object.values(etags).every((v) => /^"[0-9a-f]{32}"$/.test(v || '')), '5.5 三层都拿到 ETag', etags)

  const confirm = await api(`/v1/assets/${ticket.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: ticket.body.upload_id, etags }
  })
  eq(confirm.body.upload_status, 'verified', '5.6 confirm 后 verified', confirm.body)
  eq(confirm.body.index_status, 'ready', '5.7 INDEX_MODE=mock 直接可搜')
  ok(confirm.body.bytes === L0.length + L1.length + L2.length, '5.8 字节数按对象实况统计', confirm.body.bytes)

  const assetId = ticket.body.asset_id

  /* ---------- 6. 去重与换票复用 asset_id ---------- */
  const dup = await api('/v1/uploads/tickets', { method: 'POST', token, body: ticketBody })
  eq(dup.body.deduped, true, '6.1 同 content_sha256 第二次命中去重')
  eq(dup.body.puts, [], '6.2 去重时不下发 puts')
  eq(dup.body.asset_id, assetId, '6.3 去重返回同一个 asset_id')

  const other = { ...ticketBody, content_sha256: createHash('sha256').update('other').digest('hex') }
  const t2 = await api('/v1/uploads/tickets', { method: 'POST', token, body: other })
  const t3 = await api('/v1/uploads/tickets', { method: 'POST', token, body: other })
  eq(t3.body.asset_id, t2.body.asset_id, '6.4 未 confirm 时换票复用同一 asset_id（不产孤儿资产）')
  ok(t2.body.upload_id !== t3.body.upload_id, '6.5 但每次是新的 upload_id')

  /* ---------- 7. 检索 ---------- */
  const q = await api('/v1/dialog/query', { method: 'POST', token, body: { text: '在海边拍的', input_modality: 'text', top_k: 4 } })
  eq(q.body.result.status, 'matched', '7.1 有资产时 matched')
  eq(q.body.result.items[0].asset_id, assetId, '7.2 命中刚上传的那张')
  ok(!!q.body.result.items[0].thumb_url, '7.3 结果带 L2 缩略图地址')
  ok(q.body.latency_ms >= 0, '7.4 返回 latency_ms')
  const q2 = await api(`/v1/dialog/${q.body.turn_id}`, { token })
  eq(q2.body.status, 'matched', '7.5 轮次可按 turn_id 回查')

  /* 设备侧检索：相框只有 Device 令牌，入口必须是独立路由（不能复用 SessionGuard） */
  const dq = await api('/v1/devices/dialog/query', {
    method: 'POST',
    device: deviceToken,
    body: { text: '在海边拍的', top_k: 3 }
  })
  eq(dq.body.result.status, 'matched', '7.6 设备令牌可直接检索')
  ok(
    dq.body.result.items.map((i) => i.asset_id).includes(assetId),
    '7.7 设备检索与小程序命中同一批资产'
  )
  const dqTurn = await api(`/v1/dialog/${dq.body.turn_id}`, { token })
  eq(dqTurn.body.status, 'matched', '7.8 设备发起的轮次可按 turn_id 回查（user_id 可空）')
  const dqBadModality = await api('/v1/devices/dialog/query', {
    method: 'POST',
    device: deviceToken,
    body: { text: 'x', input_modality: 'image' }
  })
  eq(dqBadModality.status, 400, '7.9 input_modality 只接受 voice / text')

  /* ---------- 8. 列表与取图 ---------- */
  const list = await api('/v1/assets?limit=6', { token })
  ok(list.body.items.length >= 1, '8.1 列表有资产')
  const item = list.body.items.find((a) => a.asset_id === assetId)
  eq(item.upload_status, 'verified', '8.2 列表带上传态')
  eq(item.index_status, 'ready', '8.3 列表带索引态')

  const thumbRes = await fetch(item.thumb_url)
  const thumbBuf = Buffer.from(await thumbRes.arrayBuffer())
  eq(thumbBuf.length, L2.length, '8.4 缩略图可取且长度一致')

  const dl = await api(`/v1/assets/${assetId}/download-url?layer=L1`, { device: deviceToken })
  ok(dl.body.expires_in === 900, '8.5 取图凭证 15min')
  const dlBuf = Buffer.from(await (await fetch(dl.body.url)).arrayBuffer())
  ok(dlBuf.equals(L1), '8.6 L1 字节与上传一致（没被 JSON 化）')

  // 还没下发过命令 → 首页封面不能拿「最近上传的那张」冒充相框画面
  const hhFresh = await api('/v1/households/me', { token })
  eq(hhFresh.body.devices[0].now_showing, null, '8.7 从未下发命令时 now_showing 为 null')

  /* ---------- 9. 下发命令 ---------- */
  const disp = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    body: { asset_id: assetId, display_policy: 'single', ttl_s: 86400, turn_id: q.body.turn_id }
  })
  eq(disp.status, 202, '9.1 display 返回 202 受理')
  ok(!!disp.body.command_id, '9.2 返回 command_id')
  eq(disp.body.device_online, false, '9.3 离线设备仍受理，device_online=false')
  eq(disp.body.generation, 1, '9.4 首个命令 generation=1')
  ok(!!disp.body.expires_at, '9.5 返回 expires_at')

  const dispAgain = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    body: { asset_id: assetId, display_policy: 'single' }
  })
  eq(dispAgain.body.command_id, disp.body.command_id, '9.6 同一张未 ack 时复用命令，不刷 generation')
  eq(dispAgain.body.duplicate, true, '9.7 标记 duplicate')

  /* ---------- 10. 设备拉取与 ack ---------- */
  const pending = await api('/v1/devices/pending', { device: deviceToken })
  eq(pending.body.commands.length, 1, '10.1 设备取到 1 条命令')
  const cmd = pending.body.commands[0]
  eq(cmd.type, 'show_assets', '10.2 命令类型正确')
  eq(cmd.asset_ids, [assetId], '10.3 只有 asset_id，不含 URL')
  ok(cmd.generation === 1 && !!cmd.command_id, '10.4 携带 command_id 与 generation')

  const hh2 = await api('/v1/households/me', { token })
  eq(hh2.body.devices[0].online, true, '10.5 拉取后设备变在线')

  const ack = await api(`/v1/devices/pending/${cmd.command_id}/ack`, { method: 'POST', device: deviceToken })
  ok(ack.body.acked === true, '10.6 ack 成功')
  eq(ack.body.result, 'displayed', '10.6a 空请求体兼容旧设备，默认按 displayed 处理')
  const afterAck = await api('/v1/devices/pending', { device: deviceToken })
  eq(afterAck.body.commands.length, 0, '10.7 ack 后不再下发')
  const ack2 = await api(`/v1/devices/pending/${cmd.command_id}/ack`, { method: 'POST', device: deviceToken })
  eq(ack2.status, 200, '10.8 重复 ack 幂等成功（设备重启场景）')
  eq(ack2.body.result, 'displayed', '10.8a 重复 ack 保留原执行结果')

  const disp3 = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    body: { asset_id: assetId, display_policy: 'single' }
  })
  eq(disp3.body.generation, 2, '10.9 上一条已 ack，新命令 generation 递增到 2')
  eq(disp3.body.duplicate, false, '10.10 不再判定为重复')

  /* ---------- 10b. now_showing 只认已 ack 的命令 ---------- */
  const hhShow = await api('/v1/households/me', { token })
  const show = hhShow.body.devices[0].now_showing
  eq(show.asset_id, assetId, '10.11 已 ack 的命令成为当前展示')
  ok(!!show.thumb_url, '10.12 当前展示带 L2 缩略图')
  ok(!Number.isNaN(Date.parse(show.since)), '10.13 since 是合法时间')
  const showThumb = await fetch(show.thumb_url)
  eq((await showThumb.arrayBuffer()).byteLength, L2.length, '10.14 缩略图可直取')

  // 10.15：generation 2 未 ack，不能顶掉 generation 1 的展示记录
  const hhPending = await api('/v1/households/me', { token })
  eq(hhPending.body.devices[0].now_showing.since, show.since, '10.15 未 ack 的新命令不改写 now_showing')

  const failedPending = await api('/v1/devices/pending', { device: deviceToken })
  const failedCommand = failedPending.body.commands[0]
  const failedAck = await api(`/v1/devices/pending/${failedCommand.command_id}/ack`, {
    method: 'POST',
    device: deviceToken,
    body: { result: 'failed' }
  })
  eq({ status: failedAck.status, result: failedAck.body.result }, { status: 200, result: 'failed' }, '10.16 ack 保留设备渲染失败结果')
  const failedAckReplay = await api(`/v1/devices/pending/${failedCommand.command_id}/ack`, {
    method: 'POST',
    device: deviceToken,
    body: { result: 'failed' }
  })
  eq({ status: failedAckReplay.status, result: failedAckReplay.body.result }, { status: 200, result: 'failed' }, '10.16a 重复失败 ack 保留原结果')
  const invalidAck = await api(`/v1/devices/pending/${failedCommand.command_id}/ack`, {
    method: 'POST',
    device: deviceToken,
    body: { result: 'unknown' }
  })
  eq({ status: invalidAck.status, code: invalidAck.body.code }, { status: 400, code: 'INVALID_ARGUMENT' }, '10.16b 非法 ack 结果明确拒绝')
  const hhFailed = await api('/v1/households/me', { token })
  /*
   * V1.7 T26 修正了这条断言的口径（原断言是 `now_showing === null`，编码的是缺陷 B）：
   * 最新一条 acked 命令是 failed 时，`now_showing` 不该归 null —— 屏上此刻还亮着上一次
   * **成功展示**的那张（本例里恰好是同一张 assetId，10.11 已展示过）。
   * 「不伪报已上屏」的正确表达是两条同时成立：
   *   ① now_showing 仍是上一张成功展示的图；② 失败如实落在 last_command.result。
   * 两张不同资产的回归（A 上屏 → B 失败 → now_showing 仍为 A）见 display-result-e2e.mjs 2.3。
   */
  eq(hhFailed.body.devices[0].now_showing?.asset_id, assetId, '10.17 失败不清空 now_showing（屏上仍是上一张成功展示的图）')
  eq(hhFailed.body.devices[0].last_command.result, 'failed', '10.17a 失败如实记为 last_command.result=failed（不伪报已显示）')

  /* ---------- 11. 幂等键 ---------- */
  const key = 'e2e-' + randomUUID()
  const idem1 = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    key,
    body: { asset_id: assetId, display_policy: 'single' }
  })
  const idem2 = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    key,
    body: { asset_id: assetId, display_policy: 'single' }
  })
  eq(idem2.body.command_id, idem1.body.command_id, '11.1 同 Idempotency-Key 重放返回首次结果')
  eq(idem2.body.generation, idem1.body.generation, '11.2 重放不产生新 generation')

  /* ---------- 12. 反例 ---------- */
  const forbiddenField = await api('/v1/dialog/query', {
    method: 'POST',
    token,
    body: { text: 'x', household_id: login.body.household_id }
  })
  eq(forbiddenField.status, 400, '12.1 请求体带 household_id → 400')
  eq(forbiddenField.body.code, 'HOUSEHOLD_ID_FORBIDDEN', '12.2 错误码明确')

  const deviceOnApp = await api('/v1/households/me', { device: deviceToken })
  eq(deviceOnApp.status, 401, '12.3 设备令牌调业务接口被拒')

  const appOnDevice = await api('/v1/devices/pending', { token })
  eq(appOnDevice.status, 401, '12.4 会话令牌调设备接口被拒')

  const appOnDeviceQuery = await api('/v1/devices/dialog/query', {
    method: 'POST',
    token,
    body: { text: 'x' }
  })
  eq(appOnDeviceQuery.status, 401, '12.5 会话令牌调设备检索被拒')

  const noAuth = await api('/v1/households/me')
  eq(noAuth.status, 401, '12.6 无令牌被拒')

  // 签名绑定 Content-Type：把二进制当 JSON 发（wx.request 默认行为）必须失败
  const t4 = await api('/v1/uploads/tickets', {
    method: 'POST',
    token,
    body: { ...ticketBody, content_sha256: createHash('sha256').update('ct').digest('hex') }
  })
  const jsonPut = await fetch(t4.body.puts[0].url, {
    method: 'PUT',
    headers: { 'content-type': 'application/json' },
    body: JSON.stringify({ hello: 'world' })
  })
  eq(jsonPut.status, 403, '12.6 Content-Type 与票面不符 → 403（挡住二进制被 JSON 化）')

  // etag 对不上必须拒
  const etags2 = {}
  for (const put of t4.body.puts) {
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: fakeImage(put.layer + '-ct') })
    etags2[put.layer] = res.headers.get('etag')
  }
  etags2.L1 = '"00000000000000000000000000000fff"'
  const badConfirm = await api(`/v1/assets/${t4.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: t4.body.upload_id, etags: etags2 }
  })
  eq(badConfirm.status, 400, '12.7 ETag 不符 → 400')
  eq(badConfirm.body.code, 'ETAG_MISMATCH', '12.8 错误码指出是哪类问题')

  const expired = await fetch(t4.body.puts[0].url.replace(/exp=\d+/, 'exp=1'), { method: 'PUT', headers: t4.body.puts[0].headers, body: Buffer.from('x') })
  eq(expired.status, 403, '12.9 过期预签名 URL 被拒')

  /* ---------- 13. 设备长期凭据与令牌轮换（令牌 24h 到期后唯一的自救路径） ---------- */
  /* 用重放下发的那份：4.9 已验证旧凭据被作废，后续一切以最新凭据为准 */
  const deviceSecret = replay.body.device_secret
  ok(/^dsec_[A-Za-z0-9_-]{43}$/.test(deviceSecret || ''), '13.1 绑定下发一次性长期凭据', deviceSecret ? 'ok' : 'missing')

  const staleSecret = await api('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: claim.body.device_secret }
  })
  eq(staleSecret.status, 401, '13.2 配对首次下发的凭据已被重放作废')
  eq(staleSecret.body.code, 'DEVICE_SECRET_INVALID', '13.3 错误码区分「凭据错误」')

  const rot = await api('/v1/devices/token', { method: 'POST', body: { device_id: deviceId, secret: deviceSecret } })
  eq(rot.status, 200, '13.4 长期凭据可换访问令牌')
  eq(rot.body.expires_in, 86400, '13.5 新令牌 TTL 24h')
  ok((rot.body.token || '').split('.').length === 3 && rot.body.token !== token, '13.6 换到的是设备令牌（非会话令牌）')

  const rot2 = await api('/v1/devices/token', { method: 'POST', body: { device_id: deviceId, secret: deviceSecret } })
  eq(rot2.status, 200, '13.7 同一凭据可反复换（12h 一轮不会耗尽）')

  const rotatedPending = await api('/v1/devices/pending', { device: rot.body.token })
  eq(rotatedPending.status, 200, '13.8 换来的令牌能调设备接口')

  const badSecret = await api('/v1/devices/token', {
    method: 'POST',
    body: { device_id: deviceId, secret: deviceSecret.slice(0, -1) + (deviceSecret.endsWith('A') ? 'B' : 'A') }
  })
  eq(badSecret.status, 401, '13.9 凭据改动一位即失效')
  eq(badSecret.body.code, 'DEVICE_SECRET_INVALID', '13.10 错误码一致')

  const unknownDev = await api('/v1/devices/token', { method: 'POST', body: { device_id: randomUUID(), secret: deviceSecret } })
  eq(unknownDev.status, 404, '13.11 未知设备 → 404')

  const noSecret = await api('/v1/devices/token', { method: 'POST', body: { device_id: deviceId } })
  eq(noSecret.status, 400, '13.12 缺 secret → 400')

  /* ---------- 13b. 删除照片必须连带作废指向它的未执行命令 ----------
   * 只软删资产不够：队列里那条还没被拉走的 show_assets 仍在，相框一上线先拉到它，
   * 换取图凭证 404 → 走致命失败分支。云端早就知道这张没了，却让设备白跑一趟，
   * 还把屏刷成错误态。这条断言就是钉住这个「删除之后设备仍会被叫去取图」的缺口。 */
  const delBytes = [fakeImage('D0', 1200), fakeImage('D1', 800), fakeImage('D2', 400)]
  const delTicket = await api('/v1/uploads/tickets', {
    method: 'POST',
    token,
    body: {
      filename: 'del.jpg',
      content_sha256: createHash('sha256').update(Buffer.concat(delBytes)).digest('hex'),
      bytes: delBytes.reduce((n, b) => n + b.length, 0),
      layers: [
        { layer: 'L0', width: 1024, height: 768 },
        { layer: 'L1', width: 800, height: 480 },
        { layer: 'L2', width: 320, height: 192 }
      ]
    }
  })
  const delEtags = {}
  for (const put of delTicket.body.puts) {
    const bytes = delBytes[['L0', 'L1', 'L2'].indexOf(put.layer)]
    const res = await fetch(put.url, { method: 'PUT', headers: put.headers, body: bytes })
    delEtags[put.layer] = res.headers.get('etag')
  }
  const delConfirm = await api(`/v1/assets/${delTicket.body.asset_id}/confirm`, {
    method: 'POST',
    token,
    body: { upload_id: delTicket.body.upload_id, etags: delEtags }
  })
  eq(delConfirm.body.upload_status, 'verified', '13b.1 第二张照片就绪')

  const delAssetId = delTicket.body.asset_id
  const delDisp = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    body: { asset_id: delAssetId, display_policy: 'single' }
  })
  eq(delDisp.status, 202, '13b.2 先把它推到相框（相框离线，命令留在队列）')

  const beforeDel = await api('/v1/devices/pending', { device: rot.body.token })
  ok(
    beforeDel.body.commands.some((c) => c.asset_ids[0] === delAssetId),
    '13b.3 删除前队列里确实有指向它的命令'
  )

  const delRes = await api(`/v1/assets/${delAssetId}`, { method: 'DELETE', token })
  eq(delRes.status, 200, '13b.4 删除成功')
  eq(delRes.body.deleted, true, '13b.5 返回 deleted=true')

  const afterDel = await api('/v1/devices/pending', { device: rot.body.token })
  eq(
    afterDel.body.commands.some((c) => c.asset_ids[0] === delAssetId),
    false,
    '13b.6 指向已删照片的命令不再下发（设备不会白跑一趟取图 404）'
  )
  ok(
    afterDel.body.commands.some((c) => c.asset_ids[0] === assetId),
    '13b.7 与它无关的命令不受影响（不是把整条队列清空）'
  )

  const listAfterDel = await api('/v1/assets?limit=6', { token })
  eq(
    listAfterDel.body.items.some((a) => a.asset_id === delAssetId),
    false,
    '13b.8 列表里不再出现'
  )

  const pushDeleted = await api(`/v1/devices/${deviceId}/display`, {
    method: 'POST',
    token,
    body: { asset_id: delAssetId, display_policy: 'single' }
  })
  eq(pushDeleted.status, 404, '13b.9 再推已删照片 → 404')
  eq(pushDeleted.body.code, 'ASSET_NOT_FOUND', '13b.10 错误码明确')

  const delAgain = await api(`/v1/assets/${delAssetId}`, { method: 'DELETE', token })
  eq(delAgain.status, 404, '13b.11 重复删除 → 404（小程序据此当「已删」收尾）')

  /* 物理删除：软删只是「看不见」，用户点删除要的是「文件没了」。
   * 三层对象都得消失，否则家庭照片会永远留在盘上，且盘只涨不降。 */
  const hhId = login.body.household_id
  const objPath = (layer) => path.join(STORAGE_DIR, 'h', hhId, delAssetId, `${layer}.jpg`)
  const survivors = ['L0', 'L1', 'L2'].filter((l) => fs.existsSync(objPath(l)))
  eq(survivors, [], '13b.13 删除后三层对象文件都已从磁盘移除')
  eq(delRes.body.purged, 3, '13b.14 删除接口回报实际删掉 3 个对象')

  const qAfterDel = await api('/v1/dialog/query', {
    method: 'POST',
    token,
    body: { text: '任意', input_modality: 'text', top_k: 4 }
  })
  eq(
    qAfterDel.body.result.items.some((i) => i.asset_id === delAssetId),
    false,
    '13b.12 检索也搜不到已删照片（软删必须对所有读路径生效）'
  )

  /* ==================== 13c. 语音上行 + ASR（v1.1，PRD P0-4/P0-5） ====================
   * 判据不是「接口返回 200」，而是四件产品级的事：
   *   1. 说完话能出图（matched），且与**同一句话的文字检索**命中同一批资产、同序（A11）；
   *   2. 「用户没说话」是 200 + asr.status=empty，不能是 4xx（否则失败率告警会把
   *      清了清嗓子算成服务故障）；
   *   3. 每一次请求都在 turns 里留下 modality='voice' 与 asr_ms —— 否则「这台设备一天
   *      被白唤醒多少次」这个问题永远答不了；
   *   4. 设备发错字节（非 WAV / 超限）必须被拒，且**不产生 turn**。 */

  console.log('\n13c. 语音检索')

  const VOICE_TEXT = '找一下去年在海边拍的照片'
  const wav = makeWav(800)

  const vq = await voiceQuery(rot.body.token, wav.buf, {
    key: 'voice-' + randomUUID(),
    audioMs: wav.durationMs,
    mockTranscript: VOICE_TEXT
  })
  eq(vq.status, 200, '13c.1 语音检索走通（200）')
  eq(vq.body.asr?.status, 'ok', '13c.2 asr.status=ok')
  eq(vq.body.transcript, VOICE_TEXT, '13c.3 transcript 回传识别文本（只进日志与 turns，不上屏）')
  eq(vq.body.result?.status, 'matched', '13c.4 result.status=matched')
  eq(vq.body.result?.items?.[0]?.asset_id, assetId, '13c.5 命中同一张照片')
  eq(vq.body.asr?.provider, 'mock', '13c.6 ASR_MODE=mock 时 provider=mock')
  ok(
    typeof vq.body.latency_ms?.asr === 'number' &&
      typeof vq.body.latency_ms?.search === 'number' &&
      typeof vq.body.latency_ms?.total === 'number',
    '13c.7 返回分段延迟（asr / search / total）',
    vq.body.latency_ms
  )
  eq(
    Object.keys(vq.body.result.items[0]).sort(),
    ['asset_id', 'low_confidence', 'score'],
    '13c.8 设备只拿到三个字段（没有 thumb_url：相框自己换取图凭证）'
  )

  // 幂等：设备在 2.5s 掐断后重试会复用同一个 key，必须拿到同一 turn，不能重复计费 ASR
  const vKey = 'voice-idem-' + randomUUID()
  const v1 = await voiceQuery(rot.body.token, wav.buf, { key: vKey, mockTranscript: VOICE_TEXT })
  const v2 = await voiceQuery(rot.body.token, wav.buf, { key: vKey, mockTranscript: VOICE_TEXT })
  eq(v2.body.turn_id, v1.body.turn_id, '13c.9 同 Idempotency-Key 重放返回同一 turn_id')

  const vt = await api(`/v1/dialog/${vq.body.turn_id}`, { token })
  eq(vt.body.modality, 'voice', '13c.10 turns.modality=voice（双模态可对账的前提）')
  eq(vt.body.text, VOICE_TEXT, '13c.11 turns.text 存的就是 transcript')
  ok(typeof vt.body.asr_ms === 'number', '13c.12 turns.asr_ms 已落库', vt.body.asr_ms)
  eq(vt.body.asr_provider, 'mock', '13c.13 turns.asr_provider 已落库')
  eq(vt.body.audio_ms, wav.durationMs, '13c.14 turns.audio_ms 来自 X-Audio-Ms')

  // 「用户没说话」：200 + empty。写成 4xx 会让失败率告警把用户清嗓子算成故障
  const emptyVq = await voiceQuery(rot.body.token, wav.buf, {
    key: 'voice-empty-' + randomUUID(),
    mockTranscript: ''
  })
  eq(emptyVq.status, 200, '13c.15 空识别返回 200（不是 4xx）')
  eq(emptyVq.body.asr?.status, 'empty', '13c.16 asr.status=empty')
  eq(emptyVq.body.result?.items, [], '13c.17 空识别不触发检索')
  const emptyTurn = await api(`/v1/dialog/${emptyVq.body.turn_id}`, { token })
  eq(emptyTurn.body.status, 'empty', '13c.18 空识别也落 turn（否则误唤醒次数无从统计）')
  eq(emptyTurn.body.modality, 'voice', '13c.19 空识别的 turn 同样是 voice')

  // 超限：业务上限 327680B（320KiB ≈ 10s），11s 的包必须被 413 挡住
  const tooBig = await voiceQuery(rot.body.token, makeWav(11000).buf, { key: 'voice-big-' + randomUUID() })
  eq(tooBig.status, 413, '13c.20 超 327680B → 413')
  eq(tooBig.body.code, 'AUDIO_TOO_LARGE', '13c.21 错误码 AUDIO_TOO_LARGE（这是设备侧记账 bug，固件要打 ERROR）')

  // 非法字节：400，且响应里没有 turn_id —— 没识别出文本就不该产生一条检索记录
  const badBytes = await voiceQuery(rot.body.token, Buffer.from('这不是 WAV，只是一段 UTF-8 文本'), {
    key: 'voice-bad-' + randomUUID()
  })
  eq(badBytes.status, 400, '13c.22 非 WAV 字节 → 400')
  eq(badBytes.body.code, 'INVALID_ARGUMENT', '13c.23 错误码 INVALID_ARGUMENT')
  eq(badBytes.body.turn_id, undefined, '13c.24 非法请求不建 turn')

  // 150ms 的合规 WAV 也要拒：短于 200ms 基本是咳嗽/关门，送上去只换来一次「没听清」和一次计费
  const tooShort = await voiceQuery(rot.body.token, makeWav(150).buf, { key: 'voice-short-' + randomUUID() })
  eq(tooShort.status, 400, '13c.25 时长 <200ms → 400')

  const noToken = await fetch(BASE + '/v1/devices/voice/query', {
    method: 'POST',
    headers: { 'content-type': 'audio/wav' },
    body: wav.buf
  })
  eq(noToken.status, 401, '13c.26 无令牌被拒')

  const sessionOnVoice = await fetch(BASE + '/v1/devices/voice/query', {
    method: 'POST',
    headers: { 'content-type': 'audio/wav', authorization: 'Bearer ' + token },
    body: wav.buf
  })
  eq(sessionOnVoice.status, 401, '13c.27 会话令牌调设备语音入口被拒（必须是 Device 令牌）')

  // A11：同一句话，语音与文字必须命中同一批资产且**顺序一致**（同一检索内核的直接证据）
  const textQ = await api('/v1/devices/dialog/query', {
    method: 'POST',
    device: rot.body.token,
    body: { text: VOICE_TEXT, top_k: 9 }
  })
  eq(
    vq.body.result.items.map((i) => i.asset_id),
    textQ.body.result.items.map((i) => i.asset_id),
    '13c.28 A11：语音与文字检索的 asset_id 顺序完全一致'
  )

  // not_found 需要「一个没有照片的家庭」，否则 matched 只能证明链路通、不能证明结论对
  const emptyHouse = await api('/v1/auth/wechat/login', { method: 'POST', body: { code: 'e2e-code-voice-empty' } })
  const emptyCc = await api('/v1/devices/claim-code', { method: 'POST', token: emptyHouse.body.token, body: {} })
  const emptyDev = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: emptyCc.body.code, sn: 'SN-E2E-VOICE-EMPTY', name: '空户相框' }
  })
  const nf = await voiceQuery(emptyDev.body.token, wav.buf, {
    key: 'voice-nf-' + randomUUID(),
    mockTranscript: VOICE_TEXT
  })
  eq(nf.status, 200, '13c.29 空户也能正常返回 200')
  eq(nf.body.asr?.status, 'ok', '13c.30 识别本身是成功的（没听清 ≠ 没找到）')
  eq(nf.body.result?.status, 'not_found', '13c.31 库里没照片 → not_found')

  /* ---------- 13d. 给相框改名（多台用户能区分的前提） ----------
   * name 唯一的写入点是 claim，且来自设备上报 —— 固件从不传，所以每台都叫「相框」。
   * 一户两台时选择器里就是两行「相框」，这条接口是让它们能被区分开的唯一途径。 */
  const renamed = await api(`/v1/devices/${deviceId}`, { method: 'PUT', token, body: { name: '  客厅相框  ' } })
  eq(renamed.status, 200, '13d.1 改名成功')
  eq(renamed.body.name, '客厅相框', '13d.2 首尾空格被 trim')

  const hhRenamed = await api('/v1/households/me', { token })
  eq(hhRenamed.body.devices[0].name, '客厅相框', '13d.3 家庭接口读到的是新名字')

  const blankName = await api(`/v1/devices/${deviceId}`, { method: 'PUT', token, body: { name: '   ' } })
  eq(blankName.status, 400, '13d.4 纯空白被拒（存下来就是一个看不见的名字）')

  const longName = await api(`/v1/devices/${deviceId}`, {
    method: 'PUT',
    token,
    body: { name: '一二三四五六七八九十一二三四五六七' }
  })
  eq(longName.status, 400, '13d.5 超过 16 字被拒')

  const badDeviceId = await api('/v1/devices/not-a-uuid', { method: 'PUT', token, body: { name: '随便' } })
  eq(badDeviceId.status, 400, '13d.6 非法 deviceId → 400（不是 500）')

  const crossRename = await api(`/v1/devices/${deviceId}`, {
    method: 'PUT',
    token: emptyHouse.body.token,
    body: { name: '抢名字' }
  })
  eq(crossRename.status, 404, '13d.7 别的家庭改不动这台（归属由会话派生，不从 body 取）')

  /* ---------- 14. 解绑：凭据同步作废 ---------- */
  const unbind = await api(`/v1/devices/${deviceId}/unbind`, { method: 'POST', token, body: {} })
  eq(unbind.status, 200, '14.1 解绑成功')

  const afterUnbind = await api('/v1/devices/token', { method: 'POST', body: { device_id: deviceId, secret: deviceSecret } })
  eq(afterUnbind.status, 401, '14.2 解绑后凭据立即换不出令牌')
  eq(afterUnbind.body.code, 'DEVICE_UNBOUND', '14.3 错误码区分「已解绑」')

  const pendingAfterUnbind = await api('/v1/devices/pending', { device: rot.body.token })
  eq(pendingAfterUnbind.status, 404, '14.4 解绑后拉命令 → 404（设备由此触发本地清理）')

  const hhEnd = await api('/v1/households/me', { token })
  eq(hhEnd.body.devices.length, 0, '14.5 解绑后家庭不再列出该设备')

  /* ==================== 15. OTA 清单下发 ====================
   * 这条链路一旦错了，用户看到的是「相框变砖」或「每天弹升级却没一次成功」，
   * 而后者在设备侧只表现为一行 FAIL 日志，没人看得见。所以重点全在发布期：
   * 对象实况与清单声明必须对得上，否则不许放出去。 */

  console.log('\n15. OTA 清单下发')

  // 上一段把设备解绑了，这里重新配一台专用于 OTA 的机器。
  // claim 时报 fw=0.0.8，稍后用 manifest 请求报 0.0.9，才能证明是「回写」而非「登记值」。
  const otaCc = await api('/v1/devices/claim-code', { method: 'POST', token, body: {} })
  const otaDev = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: otaCc.body.code, sn: 'SN-E2E-OTA', name: 'OTA 测试机', fw: '0.0.8' }
  })
  eq(otaDev.status, 200, '15.1 配一台 OTA 测试机')
  const otaToken = otaDev.body.token

  const otaNoAuth = await api('/v1/ota/manifest?version_code=1')
  eq(otaNoAuth.status, 401, '15.2 无设备令牌 → 401（清单是设备专属接口）')

  const empty = await api('/v1/ota/manifest?version_code=1', { device: otaToken })
  eq(empty.status, 204, '15.3 没有任何发布 → 204，不是错误')
  eq(empty.body, null, '15.4 204 不带响应体')

  const img42 = fakeImage('ota-image-42', 4096)
  const sha42 = createHash('sha256').update(img42).digest('hex')
  // version_code 必须与 version 串解析值一致，否则固件算出的 cur 永远比发布版大 → 升不了级
  const mismatch = await api('/dev/ota/releases', {
    method: 'POST',
    body: { version_code: 42, version: '1.4.2', size: img42.length, sha256: sha42 }
  })
  eq(mismatch.status, 400, '15.4a code 与 version 不符 → 400')
  eq(mismatch.body.code, 'VERSION_CODE_MISMATCH', '15.4b 错误码 VERSION_CODE_MISMATCH')
  const draft = await api('/dev/ota/releases', {
    method: 'POST',
    body: { version_code: 10402, version: '1.4.2', size: img42.length, sha256: sha42 }
  })
  eq(draft.status, 201, '15.5 建发布草稿')
  ok(!!draft.body.upload && !!draft.body.upload.url, '15.6 返回上传票', draft.body)

  const pubEarly = await api(`/dev/ota/releases/${draft.body.release_id}/publish`, {
    method: 'POST',
    body: {}
  })
  eq(pubEarly.status, 400, '15.7 对象还没上传 → 拒绝发布')
  eq(pubEarly.body.code, 'OBJECT_MISSING', '15.8 错误码 OBJECT_MISSING')

  // 少传 3KB：存储层只认签名与 Content-Type，不知道清单写了多少字节，
  // 所以这一枪必须由发布侧的 size 校验挡住。
  const putShort = await rawPut(draft.body.upload.url, img42.subarray(0, 1024))
  eq(putShort.status, 200, '15.9 截断的镜像也能传上去（存储层不管清单）')
  const pubShort = await api(`/dev/ota/releases/${draft.body.release_id}/publish`, {
    method: 'POST',
    body: {}
  })
  eq(pubShort.status, 400, '15.10 字节数不符 → 拒绝发布')
  eq(pubShort.body.code, 'SIZE_MISMATCH', '15.11 错误码 SIZE_MISMATCH')

  const putOk = await rawPut(draft.body.upload.url, img42)
  eq(putOk.status, 200, '15.12 正确镜像上传成功')
  const released = await api(`/dev/ota/releases/${draft.body.release_id}/publish`, {
    method: 'POST',
    body: { rollout_pct: 100 }
  })
  eq(released.status, 200, '15.13 全量发布')
  ok(!!released.body.published_at, '15.14 published_at 已写入', released.body)

  const mf = await api('/v1/ota/manifest?version_code=1&version=0.0.9', { device: otaToken })
  eq(mf.status, 200, '15.15 低版本设备 → 200')
  eq(mf.body.version_code, 10402, '15.16 下发 version_code')
  eq(mf.body.version, '1.4.2', '15.17 下发展示版本串')
  eq(mf.body.size, img42.length, '15.18 下发字节数')
  eq(mf.body.sha256, sha42, '15.19 下发 sha256（小写）')
  ok(typeof mf.body.url === 'string' && mf.body.url.startsWith(BASE), '15.20 下载地址指向对象存储', mf.body.url)

  const dlFw = await fetch(mf.body.url)
  const fwBuf = Buffer.from(await dlFw.arrayBuffer())
  eq(createHash('sha256').update(fwBuf).digest('hex'), sha42, '15.21 下载内容 sha256 与清单一致')
  eq(dlFw.headers.get('content-type'), 'application/octet-stream', '15.22 固件按二进制下发（不是 image/jpeg）')

  const utd = await api('/v1/ota/manifest?version_code=10402', { device: otaToken })
  eq(utd.status, 204, '15.23 版本相等 → 204（相等也拒绝：允许重放旧清单等于允许降级）')

  const dupCode = await api('/dev/ota/releases', {
    method: 'POST',
    body: { version_code: 10402, version: '1.4.2-dup', size: img42.length, sha256: sha42 }
  })
  eq(dupCode.status, 409, '15.24 同 version_code 再建 → 409')
  eq(dupCode.body.code, 'RELEASE_EXISTS', '15.25 错误码 RELEASE_EXISTS')

  // 灰度 0%：设备报 10401，v10402 能装、v10403 灰度没排到它 → 必须给 v10402，不是 v10403。
  // 「给不给」和「给哪一份」是两件事，只测前者会漏掉这里。
  const img43 = fakeImage('ota-image-43', 2048)
  const sha43 = createHash('sha256').update(img43).digest('hex')
  const d43 = await api('/dev/ota/releases', {
    method: 'POST',
    body: { version_code: 10403, version: '1.4.3', size: img43.length, sha256: sha43 }
  })
  await rawPut(d43.body.upload.url, img43)
  await api(`/dev/ota/releases/${d43.body.release_id}/publish`, {
    method: 'POST',
    body: { rollout_pct: 0 }
  })
  const gray0 = await api('/v1/ota/manifest?version_code=10401', { device: otaToken })
  eq(gray0.status, 200, '15.26 灰度 0% 时仍能拿到上一版')
  eq(gray0.body.version_code, 10402, '15.27 灰度未命中 → 回退到它能装的 v10402，而不是 v10403')

  await api(`/dev/ota/releases/${d43.body.release_id}/publish`, {
    method: 'POST',
    body: { rollout_pct: 100 }
  })
  const gray100 = await api('/v1/ota/manifest?version_code=10401', { device: otaToken })
  eq(gray100.body.version_code, 10403, '15.28 提到 100% → 下发 v10403')

  // 分桶必须稳定：同一设备连查两次拿到同一个结论。
  // 不稳定的话，设备会在「有更新」与「没有」之间反复，进度条永远走不到头。
  const img44 = fakeImage('ota-image-44', 1024)
  const sha44 = createHash('sha256').update(img44).digest('hex')
  const d44 = await api('/dev/ota/releases', {
    method: 'POST',
    body: { version_code: 10404, version: '1.4.4', size: img44.length, sha256: sha44 }
  })
  await rawPut(d44.body.upload.url, img44)
  await api(`/dev/ota/releases/${d44.body.release_id}/publish`, {
    method: 'POST',
    body: { rollout_pct: 37 }
  })
  const g1 = await api('/v1/ota/manifest?version_code=10403', { device: otaToken })
  const g2 = await api('/v1/ota/manifest?version_code=10403', { device: otaToken })
  eq(g1.status, g2.status, '15.29 灰度分桶对同一设备稳定（连查两次结论一致）')
  ok([200, 204].includes(g1.status), '15.30 37% 灰度只可能命中或未命中', g1.status)

  const yank = await api(`/dev/ota/releases/${d44.body.release_id}/yank`, { method: 'POST', body: {} })
  eq(yank.status, 200, '15.31 撤回 v10404')
  ok(
    !!yank.body.yanked_at && yank.body.size === img44.length,
    '15.32 撤回记录保留且字段完整（要能回答「哪台机器装了哪个包」）',
    yank.body
  )
  const afterYank = await api('/v1/ota/manifest?version_code=10403', { device: otaToken })
  eq(afterYank.status, 204, '15.33 撤回后立刻不再下发')

  const re43 = await api('/dev/ota/releases', {
    method: 'POST',
    body: { version_code: 10404, version: '1.4.4-fix', size: img44.length, sha256: sha44 }
  })
  eq(re43.status, 201, '15.34 撤回后同码可重新发布')

  // 设备上报的版本要回写到 devices.fw，否则运维面板永远显示 claim 那天的版本，
  // 「到底有几台升上了 v43」这个问题就答不了。
  const hhOta = await api('/v1/households/me', { token })
  const otaRow = (hhOta.body.devices || []).find((d) => d.device_id === otaDev.body.device_id)
  eq(otaRow?.fw, '0.0.9', '15.35 manifest 请求回报的版本已回写 devices.fw（原为 0.0.8）')

  const relList = await api('/dev/ota/releases')
  eq(relList.status, 200, '15.36 发布列表可查（运维要回答「发过哪些版本」）')
  eq((relList.body.releases || []).length, 4, '15.37 四条记录：10402 / 10403 / 10404 已撤回 / 10404 重发')
  eq(relList.body.releases[0].version_code, 10404, '15.38 按版本倒序')
  ok(
    relList.body.releases.some((r) => r.version_code === 10404 && r.yanked_at),
    '15.39 撤回的记录仍在列表里（不是被删掉）'
  )

  console.log('\n' + (fail === 0 ? 'ALL PASS' : 'FAILED') + `  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败项：', failures.join(' | '))
  return fail === 0
}

const server = spawn(process.execPath, ['dist/main.js'], {
  cwd: path.resolve(import.meta.dirname, '..'),
  env: {
    ...process.env,
    PORT: String(PORT),
    DB_DRIVER: 'pglite',
    PGLITE_PATH: 'memory://',
    STORAGE_DRIVER: 'local',
    STORAGE_DIR,
    PUBLIC_BASE: BASE,
    JWT_SECRET: 'e2e-secret',
    STORAGE_SECRET: 'e2e-secret',
    WECHAT_MOCK: 'true',
    AUTO_MIGRATE: 'true',
    INDEX_MODE: 'mock',
    // 显式钉死 mock：默认值也是 mock，但默认值一改（比如上线前改成 http），
    // 这条 e2e 就会因为「连不上 ai-service」整段红掉，而不是给出一个可读的差异
    ASR_MODE: 'mock',
    // 显式置空，挡住 .env 里的 OTA_ADMIN_TOKEN 被 dotenv 带进来：
    // 一旦带上，/dev/ota/releases 会要求 x-admin-token，这一整段 OTA 用例全变 401。
    OTA_ADMIN_TOKEN: '',
    // e2e 所有请求都来自 127.0.0.1，配对反例会共享一个限流桶。
    // 放到 50 是为了「日后加反例不至于莫名 429」；限流本身由 claim-throttle.mjs 专测。
    CLAIM_MAX_FAILS: '50',
    NODE_ENV: 'test'
  },
  stdio: ['ignore', 'pipe', 'pipe']
})

let serverLog = ''
server.stdout.on('data', (d) => (serverLog += d.toString()))
server.stderr.on('data', (d) => (serverLog += d.toString()))

let exitCode = 1
try {
  const allOk = await run()
  exitCode = allOk ? 0 : 1
} catch (err) {
  console.error('e2e 崩溃：', err)
  console.error(serverLog.slice(-4000))
  exitCode = 1
} finally {
  server.kill('SIGKILL')
  if (exitCode !== 0) console.error('\n--- server log ---\n' + serverLog.slice(-4000))
  fs.rmSync(STORAGE_DIR, { recursive: true, force: true })
  process.exit(exitCode)
}
