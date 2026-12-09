/**
 * albums-e2e.mjs — T03 云端规则相册引擎端到端门禁（G01 / G04 / G07）
 *
 * 真起 backend（pglite 文件库 + local 存储），两阶段跑：
 *   A. 走 HTTP 完成登录 / 绑定 / 三层上传 / confirm / 收藏 / display；
 *   B. 停服后按「后台自动打标」的形态直写 asset_index（label_source='vlm'），
 *      再起服验证 6 模板命中、反例、跨户零召回、响应形状与 display_config。
 *
 * 后台写索引是为了证明 travel_memory **不需要用户标注**：这些资产 confirm 时没带
 * caption/tags，词是后台任务写进去的；本测试不新增任何用户入口。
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
// pid 派生端口：上一轮异常退出留下的进程不会让新一轮误连到旧库
const PORT = Number(process.env.ALBUMS_E2E_PORT || 8100 + (process.pid % 700))
const BASE = `http://127.0.0.1:${PORT}`
const DB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-albums-db-'))
const OBJ_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-albums-obj-'))

const S = {
  server: null,
  log: '',
  hhA: '',
  hhB: '',
  tokenA: '',
  tokenB: '',
  deviceId: '',
  deviceToken: '',
  today: '',
  yearsAgo: '',
  oldDate: '',
  future: '',
  yesterday: '',
  ids: {}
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
    JWT_SECRET: 'albums-e2e-secret',
    STORAGE_SECRET: 'albums-e2e-secret',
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

async function login(code) {
  const res = await api('/v1/auth/wechat/login', { method: 'POST', body: { code } })
  assert.ok([200, 201].includes(res.status), `登录失败 ${res.status}: ${JSON.stringify(res.body)}`)
  return { hh: res.body.household_id, token: res.body.token }
}

async function uploadAsset(token, tag, capturedAt) {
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
      content_sha256: createHash('sha256').update(tag).digest('hex'),
      bytes: bytes.reduce((n, b) => n + b.length, 0),
      ...(capturedAt ? { captured_at: capturedAt } : {}),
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
    method: 'POST',
    token,
    body: { upload_id: ticket.body.upload_id, etags }
  })
  assert.ok([200, 201].includes(confirm.status), `confirm 失败 ${tag}: ${JSON.stringify(confirm.body)}`)
  return ticket.body.asset_id
}

/** 同时吃 api() 的响应体与 itemsOf() 已解包的 body，避免测试里两套口径 */
const idsOf = (r) => (r?.items || r?.body?.items || []).map((i) => i.asset_id)
const itemsOf = async (token, template, query = '') => {
  const r = await api(`/v1/albums/${template}/items?limit=50${query}`, { token })
  assert.equal(r.status, 200, `${template} 查询失败：${JSON.stringify(r.body)}`)
  return r.body
}
const assertOk = (status) => assert.ok([200, 201, 202].includes(status), `期望 2xx，实际 ${status}`)

function dateParts(d) {
  return [d.getUTCFullYear(), d.getUTCMonth(), d.getUTCDate()]
}
function daysInMonth(year, month) {
  return new Date(Date.UTC(year, month + 1, 0)).getUTCDate()
}

before(async () => {
  const now = new Date()
  const [y, m, d] = dateParts(now)
  const ago = y - 3
  S.today = new Date(Date.UTC(y, m, d, 10, 0, 0)).toISOString()
  S.yearsAgo = new Date(Date.UTC(ago, m, Math.min(d, daysInMonth(ago, m)), 10, 0, 0)).toISOString()
  S.yesterday = new Date(Date.UTC(y, m, d - 1, 10, 0, 0)).toISOString()
  S.future = new Date(Date.UTC(y, m, d + 3, 10, 0, 0)).toISOString()
  // 月日必须与今天不同，否则 2001-01-01 会在 1 月 1 日当天误入 years_ago
  S.oldDate = m === 0 && d === 1 ? '2001-06-15T10:00:00Z' : '2001-01-01T10:00:00Z'

  await startServer()

  const a = await login('albums-e2e-A')
  const b = await login('albums-e2e-B')
  S.hhA = a.hh
  S.tokenA = a.token
  S.hhB = b.hh
  S.tokenB = b.token

  const cc = await api('/v1/devices/claim-code', { method: 'POST', token: S.tokenA, body: {} })
  assertOk(cc.status)
  const claim = await api('/v1/devices/claim', {
    method: 'POST',
    body: { code: cc.body.code, sn: 'SN-ALBUMS-A', name: '相框A' }
  })
  assertOk(claim.status)
  S.deviceId = claim.body.device_id
  S.deviceToken = claim.body.token

  const u = async (tag, capturedAt) => uploadAsset(S.tokenA, tag, capturedAt)
  S.ids.today = await u('albums-today', S.today)
  S.ids.years = await u('albums-years', S.yearsAgo)
  S.ids.fakeYears = await u('albums-fake-years', S.oldDate)
  S.ids.noCapture = await u('albums-no-capture', null)
  S.ids.travel = await u('albums-travel', S.yesterday)
  S.ids.futureTravel = await u('albums-future-travel', S.future)
  S.ids.noCaptureTravel = await u('albums-no-capture-travel', null)
  S.ids.received = await u('albums-received', S.oldDate)
  S.ids.other = await u('albums-other', S.oldDate)

  const fav = await api(`/v1/assets/${S.ids.received}/favorite`, {
    method: 'POST',
    token: S.tokenA,
    body: { favorite: true }
  })
  assertOk(fav.status)
  const display = await api(`/v1/devices/${S.deviceId}/display`, {
    method: 'POST',
    token: S.tokenA,
    body: { asset_id: S.ids.received }
  })
  assertOk(display.status)

  const foreign = await uploadAsset(S.tokenB, 'albums-foreign-travel', S.yesterday)
  S.ids.foreign = foreign

  // 停服后模拟后台自动打标：资产 confirm 时没有 caption/tags，词来自 label worker 形态的索引行
  await stopServer()
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = DB_DIR
  const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
  const db = await Db.open()
  try {
    for (const [assetId, text] of [
      [S.ids.travel, '海边 落日 度假'],
      [S.ids.futureTravel, '海边 旅行'],
      [S.ids.noCaptureTravel, '自驾 公路 出游'],
      [S.ids.fakeYears, '火箭 航天'],
      [S.ids.other, '猫咪 沙发'],
      [S.ids.foreign, '海边 旅行']
    ]) {
      await db.withHousehold(
        assetId === S.ids.foreign ? S.hhB : S.hhA,
        async (q) => {
          await q(
            `INSERT INTO asset_index
               (asset_id, household_id, search_text, source, label_source, index_version, updated_at)
             VALUES ($1, $2, $3, 'pipeline', 'vlm', 'v1', now())
             ON CONFLICT (asset_id) DO UPDATE SET search_text = EXCLUDED.search_text,
               source = 'pipeline', label_source = 'vlm', updated_at = now()`,
            [assetId, assetId === S.ids.foreign ? S.hhB : S.hhA, text]
          )
        }
      )
    }
    await db.query(
      `UPDATE devices SET prefs = $1::jsonb WHERE household_id = $2`,
      [JSON.stringify({ quiet_hours: { start: '23:30', end: '06:15' } }), S.hhA]
    )
  } finally {
    await db.close()
  }
  await startServer()
})

after(async () => {
  await stopServer()
  fs.rmSync(DB_DIR, { recursive: true, force: true })
  fs.rmSync(OBJ_DIR, { recursive: true, force: true })
})

/* ==================== 6 模板形状 ==================== */

test('templates：固定 6 项、顺序与契约一致、没有家庭聚会 / 地图入口', async () => {
  const r = await api('/v1/albums/templates', { token: S.tokenA })
  assert.equal(r.status, 200, JSON.stringify(r.body))
  assert.deepEqual(
    r.body.items.map((i) => i.template_id),
    ['recent_upload', 'today_memory', 'years_ago', 'favorite', 'recent_received', 'travel_memory']
  )
  for (const item of r.body.items) {
    assert.deepEqual(Object.keys(item).sort(), ['enabled', 'name', 'rule_hint', 'template_id'])
    assert.equal(item.enabled, true)
    assert.ok(item.rule_hint.length > 0)
  }
  const raw = JSON.stringify(r.body)
  assert.equal(raw.includes('家庭聚会'), false)
  assert.equal(raw.includes('地图'), false)
  assert.equal(raw.includes('rule_editor'), false)
})

/* ==================== 逐视图命中与反例 ==================== */

test('recent_upload：按 upload_time 倒序，limit / 游标确定且不泄漏', async () => {
  const first = await api('/v1/albums/recent_upload/items?limit=3', { token: S.tokenA })
  assert.equal(first.status, 200)
  assert.equal(first.body.items.length, 3)
  assert.ok(first.body.next_cursor, '有更多页时应给 next_cursor')
  const times = first.body.items.map((i) => Date.parse(i.upload_time))
  assert.deepEqual(times, [...times].sort((a, b) => b - a), 'upload_time 必须倒序')

  const cursor = encodeURIComponent(first.body.next_cursor)
  const second = await api(`/v1/albums/recent_upload/items?limit=3&cursor=${cursor}`, { token: S.tokenA })
  assert.equal(second.status, 200, JSON.stringify(second.body))
  const a = new Set(idsOf(first))
  for (const id of idsOf(second)) assert.equal(a.has(id), false, '游标翻页不得重复')
  assert.ok(!String(first.body.next_cursor).includes(S.hhA), '游标不许泄漏户号')

  const bad = await api('/v1/albums/recent_upload/items?cursor=not-a-cursor', { token: S.tokenA })
  assert.equal(bad.status, 400)
  assert.equal(bad.body.code, 'INVALID_CURSOR')
})

test('today_memory：只认 captured_at 为今天；缺拍摄时间不参与', async () => {
  const r = await itemsOf(S.tokenA, 'today_memory')
  const ids = idsOf(r)
  assert.ok(ids.includes(S.ids.today), '今天拍摄的资产应命中')
  assert.equal(ids.includes(S.ids.years), false, '往年今天不是今天')
  assert.equal(ids.includes(S.ids.fakeYears), false, '2001 年的资产不算今天')
  assert.equal(ids.includes(S.ids.noCapture), false, '缺 captured_at 不参与')
  const item = r.items.find((i) => i.asset_id === S.ids.today)
  assert.equal(item.capture_time, new Date(S.today).toISOString())
  assert.notEqual(item.capture_time, item.upload_time, 'capture_time 不得用 upload_time 冒充')
})

test('years_ago：跨年份同月日命中；created_at 今天也不能冒充拍摄时间', async () => {
  const r = await itemsOf(S.tokenA, 'years_ago')
  const ids = idsOf(r)
  assert.ok(ids.includes(S.ids.years), '三年前同月日的资产应命中')
  assert.equal(ids.includes(S.ids.fakeYears), false, 'captured_at 月日不同：即使 created_at 是今天也不参与')
  assert.equal(ids.includes(S.ids.today), false, '同年份今天不算往年今日')
  assert.equal(ids.includes(S.ids.noCapture), false, '缺 captured_at 不参与')
  const item = r.items.find((i) => i.asset_id === S.ids.years)
  assert.equal(item.capture_time, new Date(S.yearsAgo).toISOString())
})

test('favorite：只出收藏资产，且与收藏接口同源', async () => {
  const r = await itemsOf(S.tokenA, 'favorite')
  assert.deepEqual(idsOf(r), [S.ids.received])
  assert.equal(r.items[0].favorite, true)
})

test('recent_received：最近 show_assets 命令关联资产', async () => {
  const r = await itemsOf(S.tokenA, 'recent_received')
  assert.deepEqual(idsOf(r), [S.ids.received])
  const pending = await api('/v1/devices/pending', { device: S.deviceToken })
  assert.equal(pending.status, 200)
  assert.equal(pending.body.commands.length, 1)
  assert.deepEqual(Object.keys(pending.body.commands[0]).sort(), [
    'asset_ids',
    'command_id',
    'display_policy',
    'generation',
    'ts',
    'type'
  ])
  const raw = JSON.stringify(pending.body.commands)
  assert.equal(raw.includes('http://'), false, '命令链路只有 asset_id，不放 URL')
  assert.equal(raw.includes('display_config'), false, 'display_config 不是命令')
})

test('travel_memory：词表命中自动打标索引；缺拍摄时间不参与时间条件、不伪造地点', async () => {
  const r = await itemsOf(S.tokenA, 'travel_memory')
  const ids = idsOf(r)
  assert.ok(ids.includes(S.ids.travel), '后台写入海边词的资产应命中')
  assert.ok(ids.includes(S.ids.noCaptureTravel), '缺 captured_at 不参与时间条件，仍可凭词命中')
  assert.equal(ids.includes(S.ids.futureTravel), false, '未来拍摄时间不进时间范围')
  assert.equal(ids.includes(S.ids.fakeYears), false, '非旅行主题词不命中')
  assert.equal(ids.includes(S.ids.foreign), false, '跨户资产绝不召回')
  const noCapture = r.items.find((i) => i.asset_id === S.ids.noCaptureTravel)
  assert.equal(noCapture.capture_time, null, '缺拍摄时间返回 null，不兜底也不猜地点')
  const raw = JSON.stringify(r)
  for (const forbidden of ['location', 'gps', 'latitude', 'longitude', 'original_uri']) {
    assert.equal(raw.toLowerCase().includes(forbidden), false, `响应不得出现 ${forbidden}`)
  }
})

test('用户零操作：无标注 / 补录入口，响应只有列表与展示资源', async () => {
  for (const t of ['recent_upload', 'today_memory', 'years_ago', 'favorite', 'recent_received', 'travel_memory']) {
    const r = await itemsOf(S.tokenA, t)
    for (const item of r.items) {
      assert.deepEqual(Object.keys(item).sort(), [
        'asset_id',
        'capture_time',
        'favorite',
        'preview_url',
        'thumb_url',
        'upload_time'
      ])
      assert.ok(item.thumb_url.includes('op=get'), 'thumb_url 必须是 GET 预签名')
      assert.ok(item.preview_url.includes('op=get'), 'preview_url 必须是 GET 预签名')
      const exp = Number(new URL(item.thumb_url).searchParams.get('exp'))
      assert.ok(exp - Date.now() <= 900 * 1000, '预签名有效期必须 ≤15min')
      assert.equal(item.capture_time === null || !Number.isNaN(Date.parse(item.capture_time)), true)
    }
  }
  const missing = await api('/v1/albums/not_a_template/items', { token: S.tokenA })
  assert.equal(missing.status, 400)
  const created = await api('/v1/albums/travel_memory', { method: 'POST', token: S.tokenA, body: {} })
  assert.equal(created.status, 404, '不提供相册创建 / 规则编辑入口')
})

/* ==================== 关闭 / 替换主展示 ==================== */

test('config：替换 today_memory 主展示、关闭后为空、再开启恢复', async () => {
  const replaced = await api('/v1/albums/today_memory/config', {
    method: 'POST',
    token: S.tokenA,
    body: { enabled: true, main_asset_id: S.ids.fakeYears }
  })
  assertOk(replaced.status)
  assert.deepEqual(replaced.body, {
    template_id: 'today_memory',
    enabled: true,
    main_asset_id: S.ids.fakeYears
  })
  const withMain = await itemsOf(S.tokenA, 'today_memory')
  assert.equal(idsOf(withMain)[0], S.ids.fakeYears, '替换项应排在主展示首位')

  const off = await api('/v1/albums/today_memory/config', {
    method: 'POST',
    token: S.tokenA,
    body: { enabled: false }
  })
  assertOk(off.status)
  assert.equal(off.body.main_asset_id, null)
  assert.deepEqual(idsOf(await itemsOf(S.tokenA, 'today_memory')), [], '关闭的模板不产出')
  const tpl = await api('/v1/albums/templates', { token: S.tokenA })
  assert.equal(tpl.body.items.find((i) => i.template_id === 'today_memory').enabled, false)

  const on = await api('/v1/albums/today_memory/config', {
    method: 'POST',
    token: S.tokenA,
    body: { enabled: true }
  })
  assertOk(on.status)
  assert.ok(idsOf(await itemsOf(S.tokenA, 'today_memory')).includes(S.ids.today))
})

/* ==================== 跨户 / 归属注入 ==================== */

test('跨户召回 = 0，且不能拿别户资产替换主展示', async () => {
  // foreign 是 B 户自己的资产，不能算进 A 户集合
  const ownA = new Set(Object.entries(S.ids).filter(([key]) => key !== 'foreign').map(([, id]) => id))
  for (const t of ['recent_upload', 'today_memory', 'years_ago', 'favorite', 'recent_received', 'travel_memory']) {
    const r = await itemsOf(S.tokenB, t)
    for (const id of idsOf(r)) {
      assert.equal(ownA.has(id), false, `B 户 ${t} 不该召回 A 户资产 ${id}`)
    }
  }
  const stolen = await api('/v1/albums/today_memory/config', {
    method: 'POST',
    token: S.tokenB,
    body: { enabled: true, main_asset_id: S.ids.today }
  })
  assert.equal(stolen.status, 404, '跨户替换必须是 404，不泄露存在性')
})

test('household_id 出现在 body / query 一律 400 HOUSEHOLD_ID_FORBIDDEN', async () => {
  const inBody = await api('/v1/albums/today_memory/config', {
    method: 'POST',
    token: S.tokenA,
    body: { enabled: true, household_id: S.hhB }
  })
  assert.equal(inBody.status, 400)
  assert.equal(inBody.body.code, 'HOUSEHOLD_ID_FORBIDDEN')
  const inQuery = await api(`/v1/albums/recent_upload/items?limit=2&household_id=${S.hhB}`, {
    token: S.tokenA
  })
  assert.equal(inQuery.status, 400)
  assert.equal(inQuery.body.code, 'HOUSEHOLD_ID_FORBIDDEN')
})

/* ==================== display_config ==================== */

test('pending.display_config：来自 devices.prefs 的免打扰 + 骨架轮播 + asset_id 快照', async () => {
  const r = await api('/v1/devices/pending', { device: S.deviceToken })
  assert.equal(r.status, 200, JSON.stringify(r.body))
  const dc = r.body.display_config
  assert.ok(dc, 'pending 应带 display_config')
  assert.deepEqual(Object.keys(dc).sort(), ['album', 'portrait_pairs', 'quiet_hours', 'slideshow'])
  assert.deepEqual(dc.quiet_hours, { start: '23:30', end: '06:15' })
  assert.deepEqual(dc.slideshow, { interval_ms: 0 }, 'interval_ms 待 T04 真机标定，当前 0')
  assert.equal(dc.album.template_id, 'recent_upload')
  assert.ok(dc.album.playlist.length > 0 && dc.album.playlist.length <= 9)
  const own = new Set(idsOf(await itemsOf(S.tokenA, 'recent_upload')))
  for (const id of dc.album.playlist) assert.equal(own.has(id), true, 'playlist 只能含本户 asset_id')
  assert.deepEqual(dc.portrait_pairs, [], '缺省空组回退完整适配')
  const raw = JSON.stringify(r.body)
  for (const forbidden of ['http://', 'https://', 'location', 'original_uri']) {
    assert.equal(raw.includes(forbidden), false, `pending 响应不得出现 ${forbidden}`)
  }
})

/* ==================== G07：轮播分档（运维开关，非产品接口） ==================== */

test('prefs.slideshow_interval_ms 覆盖固件常量；坏值/缺省回到 0', async () => {
  await stopServer()
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = DB_DIR
  const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
  const { slideshowIntervalOf } = require(path.join(ROOT, 'dist', 'command', 'command.service.js'))

  /* 夹紧规则：与固件 DISPLAY_INTERVAL_MIN_MS/MAX_MS 同口径，坏值回 0 */
  assert.equal(slideshowIntervalOf({ slideshow_interval_ms: 15000 }), 15000)
  assert.equal(slideshowIntervalOf({ slideshow_interval_ms: 500 }), 1000, '低于下限夹到 1000')
  assert.equal(slideshowIntervalOf({ slideshow_interval_ms: 999999 }), 600000, '高于上限夹到 600000')
  assert.equal(slideshowIntervalOf({ slideshow_interval_ms: 'abc' }), 0, '坏值回 0（走固件常量）')
  assert.equal(slideshowIntervalOf({}), 0)
  assert.equal(slideshowIntervalOf(null), 0)

  const db = await Db.open()
  try {
    await db.query(
      `UPDATE devices SET prefs = COALESCE(prefs, '{}'::jsonb) || $2::jsonb WHERE id = $1`,
      [S.deviceId, JSON.stringify({ slideshow_interval_ms: 15000 })]
    )
  } finally {
    await db.close()
  }

  await startServer()
  const on = await api('/v1/devices/pending', { device: S.deviceToken })
  assert.equal(on.status, 200, JSON.stringify(on.body))
  assert.deepEqual(on.body.display_config.slideshow, { interval_ms: 15000 }, '运维开关生效')
  assert.deepEqual(on.body.display_config.quiet_hours, { start: '23:30', end: '06:15' }, '免打扰不受影响')

  await stopServer()
  const db2 = await Db.open()
  try {
    await db2.query(`UPDATE devices SET prefs = prefs - 'slideshow_interval_ms' WHERE id = $1`, [S.deviceId])
  } finally {
    await db2.close()
  }
  await startServer()
  const off = await api('/v1/devices/pending', { device: S.deviceToken })
  assert.deepEqual(off.body.display_config.slideshow, { interval_ms: 0 }, '删掉开关回到固件常量')
})

test('display_config 不写库：pending_commands 仍只有那条 display 命令', async () => {
  await stopServer()
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = DB_DIR
  const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
  const db = await Db.open()
  try {
    const rows = await db.query(`SELECT type, payload FROM pending_commands WHERE household_id = $1`, [S.hhA])
    assert.equal(rows.length, 1, 'display_config 不得写任何命令')
    assert.equal(rows[0].type, 'show_assets')
    assert.deepEqual(Object.keys(rows[0].payload).sort(), ['asset_ids', 'display_policy', 'turn_id'])
  } finally {
    await db.close()
  }
})
