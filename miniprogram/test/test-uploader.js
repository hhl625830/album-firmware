/**
 * uploader 模块断言（三层真实上传链路）
 *
 * 这里跑的是**真实** uploader.js + request.js，只 mock 最底层的 `wx.request` 与
 * `exif.readAll`。原因：这一层的错误在真机上几乎无法复现却代价极高 ——
 *   - 用 `wx.uploadFile` 或漏掉票面 Content-Type → 对象存储收到的不是图片字节；
 *   - ETag 取不到还硬 confirm → 服务端校验失败，用户看到「服务不可用」；
 *   - 403 不换票而是重试同一个 URL → 永远 403；
 *   - 换票复用旧幂等键 → 拿回来的还是那张过期票。
 *
 * 跑法：node test/test-uploader.js
 */
const path = require('path')
const { makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const ROOT = path.join(__dirname, '..')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 底层桩 */

const exif = require(ROOT + '/utils/exif')
exif.readAll = async (p) => Buffer.from('bin:' + p)

const uploader = require(ROOT + '/utils/uploader')
const { API } = require(ROOT + '/utils/constants')

let ticketCalls = []
let confirmCalls = []
let putCalls = []
let ticketImpl = null
let putImpl = null
let confirmImpl = null
let livePuts = 0
let peakPuts = 0

globalThis.wx = {
  /** 异步回调：真实平台不会同步 success，同步会在 task 赋值前就跑到 untrack */
  request(o) {
    let aborted = false
    const done = (fn, ms) => setTimeout(() => { if (!aborted) fn() }, ms || 0)
    const task = {
      abort: () => {
        if (aborted) return
        aborted = true
        setTimeout(() => o.fail({ errMsg: 'request:fail abort' }), 0)
      }
    }

    if (o.url.indexOf(API.uploadTickets) >= 0) {
      ticketCalls.push({ data: o.data, header: o.header, idem: o.header['Idempotency-Key'] })
      const r = ticketImpl(o)
      done(() => {
        if (r.fail) o.fail({ errMsg: r.fail })
        else o.success({ statusCode: r.statusCode || 200, data: r.data, header: {} })
      })
      return task
    }

    if (o.url.indexOf('/confirm') >= 0) {
      confirmCalls.push({ url: o.url, data: o.data, idem: o.header['Idempotency-Key'] })
      const r = confirmImpl ? confirmImpl(o) : { data: { upload_status: 'verified', index_status: 'ready' } }
      done(() => o.success({ statusCode: 200, data: r.data, header: {} }))
      return task
    }

    // 其余一律视为预签名 PUT
    livePuts++
    peakPuts = Math.max(peakPuts, livePuts)
    putCalls.push({ url: o.url, method: o.method, data: o.data, header: o.header, dataType: o.dataType })
    const r = putImpl(o, putCalls.length)
    done(() => {
      livePuts--
      if (r.fail) o.fail({ errMsg: r.fail })
      else if (r.status) o.success({ statusCode: r.status, data: '', header: r.header || {} })
      else o.success({ statusCode: 200, data: '', header: r.header === undefined ? { ETag: '"etag-' + putCalls.length + '"' } : r.header })
    }, r.slow ? 40 : 0)
    return task
  },
  getStorageSync: () => '',
  setStorageSync: () => {},
  removeStorageSync: () => {}
}

/* ------------------------------------------------------------------ 夹具 */

function makeItem() {
  return {
    id: 'item_1',
    name: 'a.jpg',
    contentSha256: 'sha256_abc',
    capturedAt: '2026-11-01T08:00:00Z',
    layers: {
      L0: { path: '/tmp/L0.jpg', bytes: 1000, width: 1024, height: 683 },
      L1: { path: '/tmp/L1.jpg', bytes: 2000, width: 800, height: 480 },
      L2: { path: '/tmp/L2.jpg', bytes: 300, width: 320, height: 192 }
    }
  }
}

const TOTAL = 3300

function makeTicket(over) {
  return Object.assign(
    {
      asset_id: 'asset_1',
      upload_id: 'up_1',
      puts: ['L0', 'L1', 'L2'].map((l) => ({
        layer: l,
        url: 'https://cos.example.com/' + l,
        expires_in: 900,
        headers: { 'Content-Type': 'image/jpeg' }
      }))
    },
    over
  )
}

function reset(over = {}) {
  ticketCalls = []
  confirmCalls = []
  putCalls = []
  livePuts = 0
  peakPuts = 0
  ticketImpl = over.ticket || (() => ({ data: makeTicket() }))
  putImpl = over.put || (() => ({}))
  confirmImpl = over.confirm || null
}

;(async () => {
  /* ============ 1. 票面请求体 ============ */
  reset()
  await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() })
  const body = ticketCalls[0].data
  chk('1.1 带 content_sha256（去重靠它）', body.content_sha256, 'sha256_abc')
  chk('1.2 bytes 是三层合计（与落盘量一致）', body.bytes, TOTAL)
  chk('1.3 三层都申报', body.layers.map((l) => l.layer).join(','), 'L0,L1,L2')
  chk('1.4 申报每层尺寸（服务端要据此校验规格）', body.layers[1].width + 'x' + body.layers[1].height, '800x480')
  chk('1.5 有拍摄时间就带上', body.captured_at, '2026-11-01T08:00:00Z')
  chk('1.6 取票带幂等键', !!ticketCalls[0].idem, true)

  reset()
  const noCaptured = makeItem()
  delete noCaptured.capturedAt
  await uploader.uploadAsset({ item: noCaptured, token: 't1', keys: uploader.makeKeys() })
  chk('1.7 没有拍摄时间就不传该字段（不是传 null）', 'captured_at' in ticketCalls[0].data, false)

  /* ============ 2. PUT 的形状 ============ */
  reset()
  await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() })
  chk('2.1 PUT 用 PUT 方法', putCalls[0].method, 'PUT')
  chk('2.2 data 是 ArrayBuffer 本体（不是包装对象）', Buffer.isBuffer(putCalls[0].data) || putCalls[0].data instanceof ArrayBuffer, true)
  chk('2.3 三层顺序执行（串行，不并发打满）', putCalls.map((p) => p.url.slice(-2)).join(','), 'L0,L1,L2')
  chk('2.4 单张照片内部同一时刻只有一个 PUT 在途', peakPuts, 1)
  chk('2.5 用票面下发的 Content-Type', putCalls[0].header['Content-Type'], 'image/jpeg')
  chk('2.6 预签名 URL 自带签名，不能再带 Authorization', 'Authorization' in putCalls[0].header, false)
  chk('2.7 响应按 text 读（对象存储 200 是空体，不必 JSON.parse）', putCalls[0].dataType, 'text')

  /* ============ 3. confirm ============ */
  chk('3.1 confirm 打到该资产', confirmCalls[0].url.endsWith('/v1/assets/asset_1/confirm'), true)
  chk('3.2 带 upload_id（服务端凭它找上传记录）', confirmCalls[0].data.upload_id, 'up_1')
  chk('3.3 三层 ETag 齐全', Object.keys(confirmCalls[0].data.etags).sort().join(','), 'L0,L1,L2')
  chk('3.4 ETag 原样回填（含引号，不裁剪）', confirmCalls[0].data.etags.L0, '"etag-1"')
  chk('3.5 confirm 也带幂等键', !!confirmCalls[0].idem, true)

  /* ============ 4. ETag 头大小写 ============ */
  reset({ put: () => ({ header: { etag: 'lower-case' } }) })
  const lower = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() })
  chk('4.1 网关回小写 etag 也要取到', lower.etags.L0, 'lower-case')

  reset({ put: () => ({ header: {} }) })
  chk(
    '4.2 取不到 ETag 就报错，不猜不伪造',
    await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() }).then(() => 'no-throw', (e) => e.code),
    'SERVER'
  )
  chk('4.3 缺 ETag 时不能继续 confirm', confirmCalls.length, 0)

  /* ============ 5. 去重命中 ============ */
  reset({ ticket: () => ({ data: makeTicket({ deduped: true }) }) })
  const dup = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() })
  chk('5.1 去重时标 deduped', dup.deduped, true)
  chk('5.2 复用已有 asset_id', dup.assetId, 'asset_1')
  chk('5.3 一个 PUT 都不发', putCalls.length, 0)
  chk('5.4 也不 confirm（服务端已有该资产）', confirmCalls.length, 0)

  /* ============ 6. 进度 ============ */
  reset()
  const seen = []
  await uploader.uploadAsset({
    item: makeItem(),
    token: 't1',
    keys: uploader.makeKeys(),
    onProgress: (pct) => seen.push(pct)
  })
  chk('6.1 进度逐层推进', seen.join(','), '30,91,100')
  chk('6.2 最后是 100%', seen[seen.length - 1], 100)

  /* ============ 7. 403：换票重来 ============ */
  // 第一轮第一层就 403：EXPIRED 会中断整轮（重试同一个签名 URL 没有意义）
  reset({ put: (o, n) => (n === 1 ? { status: 403 } : {}) })
  const re = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() })
  chk('7.1 换票后仍能传完', re.assetId, 'asset_1')
  chk('7.2 真的换了票', ticketCalls.length, 2)
  chk('7.3 换票必须换幂等键（沿用旧键拿回的还是过期票）', ticketCalls[1].idem !== ticketCalls[0].idem, true)
  chk('7.4 第二轮从第一层重来（不是接着第 2 层）', putCalls.length === 4 && putCalls[1].url.endsWith('/L0'), true)

  /* ============ 8. 连续 403：两轮后放弃 ============ */
  reset({ put: () => ({ status: 403 }) })
  const stale = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() }).then(
    () => null,
    (e) => e
  )
  chk('8.1 两轮都不成要报错', stale.code, 'UPLOAD_TIMEOUT')
  chk('8.2 标记 ETag 已作废（调用方要清记录）', stale.staleTicket, true)
  chk('8.3 只换一次票，不无限重试', ticketCalls.length, 2)

  /* ============ 9. 网络错误重试 ============ */
  reset({ put: (o, n) => (n === 1 ? { fail: 'request:fail timeout' } : {}) })
  await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() })
  chk('9.1 传输类错误会重试（L0 失败后重试成功）', putCalls.length, 4)
  chk('9.2 换的不是票（票没过期）', ticketCalls.length, 1)

  reset({ put: () => ({ fail: 'request:fail' }) })
  const netErr = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() }).then(
    () => null,
    (e) => e
  )
  chk('9.3 重试用尽后失败', netErr.code, 'NETWORK')
  chk('9.4 单层最多 3 次尝试（首次 + 2 次重试）', putCalls.length, 3)

  /* ============ 10. 状态码分类 ============ */
  // 5xx 归传输类：对象存储偶发 5xx 重试通常就过，直接报错反而逼用户重选照片
  reset({ put: () => ({ status: 503 }) })
  const svcErr = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() }).then(
    () => null,
    (e) => e
  )
  chk('10.1 5xx 归到可重试的网络类', svcErr.code, 'NETWORK')
  chk('10.2 重试用尽（3 次）', putCalls.length, 3)

  // 4xx（非签名类）是确定性失败：重试同一个 URL 不会变好
  reset({ put: () => ({ status: 400 }) })
  const badReq = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() }).then(
    () => null,
    (e) => e
  )
  chk('10.3 400 归服务端故障', badReq.code, 'SERVER')
  chk('10.4 不重试（只打了一次）', putCalls.length, 1)

  /* ============ 11. 中止 ============ */
  // 平台把 abort 报成 errMsg 里的 abort：不能当网络错误重试
  reset({ put: () => ({ fail: 'request:fail abort' }) })
  const aborted = await uploader.uploadAsset({ item: makeItem(), token: 't_abort', keys: uploader.makeKeys() }).then(
    () => null,
    (e) => e
  )
  chk('11.1 平台回执 abort → 标 aborted', aborted.aborted, true)
  chk('11.2 abort 不重试、不继续下一层', putCalls.length, 1)

  // 外部主动中止（onUnload 走这条）
  reset({ put: () => ({ slow: true }) })
  const running = uploader.uploadAsset({ item: makeItem(), token: 'tk', keys: uploader.makeKeys() })
  await new Promise((r) => setTimeout(r, 10)) // 等票回来、第一层 PUT 已在途
  const killed = uploader.abort('tk')
  const abortErr = await running.then(() => null, (e) => e)
  chk('11.3 abort(token) 中止在途请求', killed >= 1, true)
  chk('11.4 上传以 aborted 收尾（页面据此不留红字）', abortErr.aborted, true)

  /* ============ 12. 并发池 ============ */
  let live = 0
  let peak = 0
  const order = []
  await uploader.runPool([1, 2, 3, 4, 5], 3, async (n) => {
    live++
    peak = Math.max(peak, live)
    await new Promise((r) => setTimeout(r, 5))
    order.push(n)
    live--
  })
  chk('12.1 并发峰值等于上限', peak, 3)
  chk('12.2 全部任务都跑了', order.length, 5)

  const boom = []
  await uploader.runPool([1, 2, 3], 2, async (n) => {
    boom.push(n)
    if (n === 1) throw new Error('单张失败')
  })
  chk('12.3 单张失败不中断整批（其余照片必须继续传完）', boom.slice().sort().join(','), '1,2,3')

  /* ============ 13. 续传 ============ */
  reset()
  const rsmTicket = makeTicket()
  rsmTicket.__fetchedAt = Date.now()
  const resumed = await uploader.uploadAsset({
    item: makeItem(),
    token: 't1',
    keys: uploader.makeKeys(),
    resume: { ticket: rsmTicket, etags: { L0: '"done"' } }
  })
  chk('13.1 已完成层跳过（不重复消耗流量）', putCalls.map((p) => p.url.slice(-2)).join(','), 'L1,L2')
  chk('13.2 不重新取票', ticketCalls.length, 0)
  chk('13.3 旧 ETag 一并回填给 confirm', resumed.etags.L0, '"done"')
  chk('13.4 标出这是续传', resumed.resumed, true)

  const startPct = []
  reset()
  const t2 = makeTicket()
  t2.__fetchedAt = Date.now()
  await uploader.uploadAsset({
    item: makeItem(),
    token: 't1',
    keys: uploader.makeKeys(),
    resume: { ticket: t2, etags: { L0: '"done"' } },
    onProgress: (pct) => startPct.push(pct)
  })
  chk('13.5 进度从已完成层起算（不从 0 重爬）', startPct[0], 30)

  // 票已过期：不能拿旧票去 PUT
  reset()
  const expired = makeTicket()
  expired.__fetchedAt = Date.now() - 900 * 1000
  await uploader.uploadAsset({
    item: makeItem(),
    token: 't1',
    keys: uploader.makeKeys(),
    resume: { ticket: expired, etags: { L0: '"stale"' } }
  })
  chk('13.6 票过期就不续传，重新取票', ticketCalls.length, 1)
  chk('13.7 过期票的 ETag 全部作废（新 upload_id 配旧 ETag 会被拒）', putCalls.length, 3)

  /* ============ 14. 层不符 ============ */
  reset({
    ticket: () => {
      const t = makeTicket()
      t.puts.push({ layer: 'L9', url: 'https://cos/L9', expires_in: 900, headers: {} })
      return { data: t }
    }
  })
  const unknown = await uploader.uploadAsset({ item: makeItem(), token: 't1', keys: uploader.makeKeys() }).then(
    () => null,
    (e) => e
  )
  chk('14.1 票面下发了我们没有的层，必须报错暴露', unknown.code, 'SERVER')

  /* ============ 15. 幂等键 ============ */
  const k1 = uploader.makeKeys()
  chk('15.1 两个键不同（票与 confirm 各一个）', k1.ticket !== k1.confirm, true)
  chk('15.2 带可识别的 mp_ 前缀（服务端按前缀分流排障）', k1.ticket.indexOf('mp_'), 0)

  exit()
})()
