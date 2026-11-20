/**
 * live.mjs — 小程序**真实代码** × **真后端** 的联调断言
 *
 * 为什么要单独一条：`test/` 下的 511 条断言全部跑在 mock 上，它们能证明页面逻辑自洽，
 * 却不能证明「我们发出去的请求，服务端真的认」。路径写错、字段名写错、header 大小写、
 * 二进制被 JSON 化、401 续期链断掉 —— 这几类问题在 mock 里永远是绿的。
 *
 * 做法：起一个真后端（pglite + 本地对象存储），把 `wx.request` 换成一个走 `fetch` 的壳，
 * 然后**原样调用** `utils/auth.js`、`utils/request.js`、`utils/uploader.js`、`utils/command.js`。
 * 中间没有任何替身，错了就是真的错了。
 *
 * 跑法：node test/live.mjs            （需要 backend/dist，缺了会先 build）
 *      MP_LIVE_PORT=8000 node test/live.mjs
 *
 * 与 `run.sh` 分开的原因：这条要求 127.0.0.1:8000 可写、要起进程、要写磁盘，
 * 不适合混进「随时可跑、只读」的安静套件。
 */
import { spawn, spawnSync } from 'node:child_process'
import { createHash, randomUUID } from 'node:crypto'
import fs from 'node:fs'
import { createRequire } from 'node:module'
import os from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const HERE = path.dirname(fileURLToPath(import.meta.url))
const MP = path.resolve(HERE, '..')
const BE = path.resolve(MP, '..', 'backend')
const require = createRequire(import.meta.url)

/* 端口必须与 utils/constants.js 的 API_BASE.dev 一致：联调要验证的就是「发出去的那份配置」，
   换端口等于测了另一套东西 */
const PORT = Number(process.env.MP_LIVE_PORT || 8000)
const BASE = `http://127.0.0.1:${PORT}`
const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-live-'))
const TMP_FILES = []

let pass = 0
const failures = []

function ok(cond, name, extra) {
  if (cond) {
    pass++
    console.log('  PASS ' + name)
  } else {
    failures.push(name)
    console.log('  FAIL ' + name + (extra !== undefined ? '  → ' + JSON.stringify(extra) : ''))
  }
}

const eq = (a, b, name) => ok(JSON.stringify(a) === JSON.stringify(b), name, { got: a, want: b })

/* ------------------------------------------------------------------ 后端 */

async function reachable() {
  try {
    const res = await fetch(BASE + '/v1/households/me')
    return res.status > 0
  } catch {
    return false
  }
}

function buildIfNeeded() {
  if (fs.existsSync(path.join(BE, 'dist', 'main.js'))) return
  console.log('· backend/dist 不存在，先编译（约 10s）')
  const r = spawnSync('npm', ['run', 'build'], { cwd: BE, stdio: 'inherit' })
  if (r.status !== 0) {
    console.error('后端编译失败，联调无法继续')
    process.exit(1)
  }
}

async function startServer() {
  if (await reachable()) {
    console.log(`· ${BASE} 已有服务在跑，直接复用（不清理它的数据）`)
    return null
  }
  buildIfNeeded()
  const child = spawn(process.execPath, ['dist/main.js'], {
    cwd: BE,
    env: {
      ...process.env,
      PORT: String(PORT),
      DB_DRIVER: 'pglite',
      PGLITE_PATH: 'memory://',
      STORAGE_DRIVER: 'local',
      STORAGE_DIR,
      PUBLIC_BASE: BASE,
      JWT_SECRET: 'live-secret',
      STORAGE_SECRET: 'live-secret',
      WECHAT_MOCK: 'true',
      AUTO_MIGRATE: 'true',
      INDEX_MODE: 'mock',
      NODE_ENV: 'test'
    },
    stdio: ['ignore', 'ignore', 'pipe']
  })
  child.stderr.on('data', (b) => {
    const s = String(b)
    if (/error|Error/.test(s)) process.stderr.write('[backend] ' + s)
  })

  for (let i = 0; i < 120; i++) {
    if (await reachable()) return child
    await new Promise((r) => setTimeout(r, 250))
  }
  child.kill('SIGKILL')
  throw new Error('后端 30s 内没起来')
}

/* ------------------------------------------------------------------ wx 壳 */

/** 微信 GET 会把 data 拼进 query，服务端与页面都依赖这个行为，壳里必须照做 */
function withQuery(url, data) {
  if (!data) return url
  const qs = new URLSearchParams(data).toString()
  if (!qs) return url
  return url + (url.includes('?') ? '&' : '?') + qs
}

function installWx(code) {
  const storage = new Map()

  globalThis.wx = {
    request(opts) {
      const method = opts.method || 'GET'
      const headers = Object.assign({}, opts.header || {})
      let url = opts.url
      let body

      if (method === 'GET') {
        url = withQuery(url, opts.data)
      } else if (opts.data !== undefined) {
        const d = opts.data
        if (Buffer.isBuffer(d) || d instanceof ArrayBuffer || ArrayBuffer.isView(d)) body = d
        else if (typeof d === 'string') body = d
        else body = JSON.stringify(d)
      }

      const ac = new AbortController()
      fetch(url, { method, headers, body, signal: ac.signal })
        .then(async (res) => {
          const text = await res.text()
          let data = text
          // dataType:'text' 表示调用方明确不要 JSON 解析（对象存储 200 的响应体是空的）
          if (opts.dataType !== 'text') {
            try {
              data = text ? JSON.parse(text) : null
            } catch {
              data = text
            }
          }
          const header = {}
          res.headers.forEach((v, k) => {
            header[k] = v
          })
          if (opts.success) opts.success({ statusCode: res.status, data, header })
        })
        .catch((err) => {
          if (opts.fail) opts.fail({ errMsg: 'request:fail ' + (err && err.message) })
        })

      return {
        abort() {
          ac.abort()
        }
      }
    },

    login({ success }) {
      success({ code })
    },

    getStorageSync: (k) => (storage.has(k) ? storage.get(k) : ''),
    setStorageSync: (k, v) => storage.set(k, v),
    removeStorageSync: (k) => storage.delete(k),

    getFileSystemManager: () => ({
      readFile({ filePath, success, fail }) {
        fs.readFile(filePath, (err, data) => (err ? fail && fail(err) : success && success({ data })))
      }
    }),

    getAccountInfoSync: () => ({ miniProgram: { envVersion: 'develop', version: '' } }),
    showToast: () => {},
    showLoading: () => {},
    hideLoading: () => {}
  }
}

/* ------------------------------------------------------------------ 设备侧（原生 fetch，不属于小程序代码） */

async function raw(p, { method = 'GET', token, device, body } = {}) {
  const headers = { 'content-type': 'application/json' }
  // 设备接口用 Device 前缀：小程序代码不该碰，所以这里走原生 fetch
  if (token) headers.authorization = 'Bearer ' + token
  if (device) headers.authorization = 'Device ' + device
  const res = await fetch(BASE + p, {
    method,
    headers,
    body: body === undefined ? undefined : JSON.stringify(body)
  })
  const text = await res.text()
  let json = null
  try {
    json = text ? JSON.parse(text) : null
  } catch {
    json = { raw: text }
  }
  return { status: res.status, body: json }
}

/** 造一层「照片」并落到临时文件：uploader 会用 wx.getFileSystemManager().readFile 读它 */
function tmpLayer(seed, size) {
  const buf = Buffer.alloc(size)
  const h = createHash('sha256').update(seed).digest()
  for (let i = 0; i < size; i++) buf[i] = h[i % h.length] ^ (i & 0xff)
  const p = path.join(STORAGE_DIR, 'layer-' + seed + '.jpg')
  fs.writeFileSync(p, buf)
  TMP_FILES.push(p)
  return { path: p, bytes: buf.length, buf }
}

/* ------------------------------------------------------------------ 主流程 */

let server = null

try {
  server = await startServer()

  /* 每次跑用一个新 code → 新 openid → 新家庭，互不污染（复用别人服务时尤其重要） */
  const code = 'live-' + randomUUID()
  installWx(code)
  globalThis.getApp = () => ({ globalData: {} })

  const auth = require(MP + '/utils/auth')
  const { get, post, del } = require(MP + '/utils/request')
  const { API } = require(MP + '/utils/constants')
  const uploader = require(MP + '/utils/uploader')
  const command = require(MP + '/utils/command')

  console.log('\n1. 登录（utils/auth.js → wx.login + POST /v1/auth/wechat/login）')
  const session = await auth.ensureSession()
  ok(!!session.token, '1.1 拿到会话 token')
  ok(session.token.split('.').length === 3, '1.2 是 JWT（三段）')
  eq(await get(API.householdMe).then((h) => h.devices.length), 0, '1.3 新家庭下没有设备')

  console.log('\n2. 配对：小程序出码 → 设备凭码绑定')
  const cc = await post(API.deviceClaimCode, {})
  ok(/^\d{6}$/.test(cc.code || ''), '2.1 claim-code 返回 6 位码', cc.code)
  const claim = await raw('/v1/devices/claim', {
    method: 'POST',
    body: { code: cc.code, sn: 'SN-LIVE-' + code.slice(-6), fw: '0.1.0', name: '联调相框' }
  })
  eq(claim.status, 200, '2.2 设备绑定成功')
  const deviceToken = claim.body.token
  ok(!!deviceToken, '2.3 设备拿到令牌')

  const hh = await get(API.householdMe)
  eq(hh.devices.length, 1, '2.4 首页接口能看到这台设备')
  eq(hh.devices[0].name, '联调相框', '2.5 设备名透传')

  console.log('\n3. 上传：utils/uploader.js 打真票、真 PUT、真 confirm')
  const L0 = tmpLayer('L0', 3000)
  const L1 = tmpLayer('L1', 2000)
  const L2 = tmpLayer('L2', 900)
  const item = {
    id: 'live-item-1',
    name: 'live.jpg',
    contentSha256: createHash('sha256').update(Buffer.concat([L0.buf, L1.buf, L2.buf])).digest('hex'),
    capturedAt: '2025-08-11T10:22:31Z',
    layers: {
      L0: { path: L0.path, bytes: L0.bytes, width: 1024, height: 768 },
      L1: { path: L1.path, bytes: L1.bytes, width: 800, height: 480 },
      L2: { path: L2.path, bytes: L2.bytes, width: 320, height: 192 }
    }
  }

  const progress = []
  const up = await uploader.uploadAsset({
    item,
    token: 'live-t1',
    keys: uploader.makeKeys(),
    onProgress: (pct) => progress.push(pct)
  })
  ok(!!up.assetId, '3.1 confirm 后拿到 asset_id', up.assetId)
  eq(up.deduped, false, '3.2 首次上传不是去重命中')
  eq(Object.keys(up.etags || {}).sort().join(','), 'L0,L1,L2', '3.3 三层 ETag 齐全（票面 header + 大小写不敏感读取都对）')
  ok(progress.length > 0 && progress[progress.length - 1] === 100, '3.4 进度走到 100', progress)

  const again = await uploader.uploadAsset({ item, token: 'live-t2', keys: uploader.makeKeys() })
  eq(again.deduped, true, '3.5 同 content_sha256 再传 → 服务端判去重')
  eq(again.assetId, up.assetId, '3.6 去重回到同一个 asset_id')

  console.log('\n4. 读：列表 / 检索 / 缩略图')
  const list = await get(API.assets, { limit: 6 })
  ok(list.items.some((a) => a.asset_id === up.assetId), '4.1 列表里有刚传的那张')
  const mine = list.items.find((a) => a.asset_id === up.assetId)
  ok(!!mine.thumb_url, '4.2 带回 L2 缩略图地址')
  eq((await fetch(mine.thumb_url)).status, 200, '4.3 缩略图地址可直接取（凭证有效）')

  const q = await post(API.dialogQuery, { text: '在海边拍的', input_modality: 'text', top_k: 4 })
  eq(q.result.status, 'matched', '4.4 检索 matched')
  ok(q.result.items.some((i) => i.asset_id === up.assetId), '4.5 结果里有这张')
  ok(!!q.result.items[0].thumb_url, '4.6 结果项带缩略图')

  console.log('\n5. 下发命令：utils/command.js → 设备拉取 → ack')
  const pushed = await command.pushDisplay({ assetId: up.assetId, turnId: q.turn_id })
  ok(!!pushed.commandId, '5.1 拿到 command_id（成功判据只认它）')
  eq(pushed.deviceOnline, false, '5.2 设备还没拉过命令 → 离线，但受理成功')

  const pending = await raw('/v1/devices/pending', { device: deviceToken })
  eq(pending.body.commands.length, 1, '5.3 设备取到 1 条命令')
  eq(pending.body.commands[0].asset_ids, [up.assetId], '5.4 命令里只有 asset_id，不含 URL')

  const ack = await raw(`/v1/devices/pending/${pushed.commandId}/ack`, { method: 'POST', device: deviceToken })
  eq(ack.body.acked, true, '5.5 ack 成功')

  const hhShown = await get(API.householdMe)
  eq(hhShown.devices[0].now_showing.asset_id, up.assetId, '5.6 ack 之后 now_showing 指向它')
  ok(!!hhShown.devices[0].now_showing.thumb_url, '5.7 首页封面有图可取')

  console.log('\n6. 删除：utils/request.js 的 del() → 连带作废未执行命令')
  await command.pushDisplay({ assetId: up.assetId })
  const pendBefore = await raw('/v1/devices/pending', { device: deviceToken })
  eq(pendBefore.body.commands.length, 1, '6.1 删除前队列里有一条新命令')

  const removed = await del(API.assetDelete(up.assetId))
  eq(removed.deleted, true, '6.2 删除成功（DELETE 路由与幂等头都对）')

  const pendAfter = await raw('/v1/devices/pending', { device: deviceToken })
  eq(pendAfter.body.commands.length, 0, '6.3 指向已删照片的命令被作废，不再下发')

  const listAfter = await get(API.assets, { limit: 6 })
  eq(listAfter.items.some((a) => a.asset_id === up.assetId), false, '6.4 列表里不再出现')

  const pushDeleted = await command.pushDisplay({ assetId: up.assetId }).then(() => null, (e) => e)
  eq(command.describeError(pushDeleted).code, 'ASSET_NOT_FOUND', '6.5 再推已删照片 → 映射到「已不在相册」')
  eq(command.describeError(pushDeleted).toast, '这张照片已不在相册里', '6.6 文案来自统一出口')

  console.log('\n7. 401 自动续期：换掉会话再请求，必须自己救回来')
  const goodToken = auth.getToken()
  // 令牌换成垃圾串 + 标记过期，逼 request.js 走 refresh 分支（不是靠时间巧合）
  auth.saveSession({ token: 'garbage.token.value', refreshToken: session.refreshToken, expires_at: Date.now() - 1 })
  const rescued = await get(API.householdMe)
  ok(!!rescued && Array.isArray(rescued.devices), '7.1 过期令牌下仍拿到数据（refresh + 重试一次）')
  ok(auth.getToken() !== 'garbage.token.value', '7.2 本地令牌已被换掉')
  /*
   * 不能断言「新令牌串 ≠ 旧令牌串」：JWT 的 iat/exp 精确到秒，
   * 同一秒内签出来的两张令牌字节完全相同（已实测）。真正该验的是「有效期被续上了」。
   */
  ok(auth.getSession().expires_at > Date.now() + 60 * 1000, '7.3 续期后本地有效期在未来（不会每次请求都重登）')

  const claims = (t) => JSON.parse(Buffer.from(t.split('.')[1], 'base64url').toString())
  eq(
    [claims(auth.getToken()).sub, claims(auth.getToken()).hh],
    [claims(goodToken).sub, claims(goodToken).hh],
    '7.4 续期不换身份（sub/hh 与首登一致）'
  )

  console.log('')
  if (failures.length) {
    console.log(`联调断言 ${pass} 通过 / ${failures.length} 失败`)
    failures.forEach((f) => console.log('  ✗ ' + f))
    process.exitCode = 1
  } else {
    console.log(`联调断言全部通过（${pass} 条）：小程序真实代码 × 真后端`)
  }
} catch (err) {
  console.error('\n联调中断：', err && err.message)
  process.exitCode = 1
} finally {
  if (server) server.kill('SIGKILL')
  TMP_FILES.forEach((p) => {
    try {
      fs.unlinkSync(p)
    } catch {
      /* 已删 */
    }
  })
  try {
    fs.rmSync(STORAGE_DIR, { recursive: true, force: true })
  } catch {
    /* 忽略 */
  }
}
