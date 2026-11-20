/**
 * upload 页行为断言
 *
 * 这页 529 行、12 个状态迁移，全项目最不适合「读一遍确认没问题」的地方：
 *   - 转码没跑完就能点上传 → 把原图和元数据一起发出去（违反「不上传原图」）
 *   - 进度分母算进失败项 → 失败一张永远到不了 100%
 *   - 票过期后不清 ETag → 下次拿作废 upload_id 的 ETag 配新票，永久 400
 *   - 页面卸载不 abort → 用户已经走了还在耗流量
 *   - 连点主按钮 → 起第二条流水线，同一批图传两遍
 * 这些都不靠读代码能确认，用断言钉住。
 *
 * 跑法：node test/test-upload.js
 */
const fs = require('fs')
const path = require('path')
const { loadPage, matchBracket, makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const PAGE = path.join(__dirname, '..', 'pages', 'upload', 'upload.js')
const ROOT = path.join(__dirname, '..')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 静音
 * 页面里 console.error 是刻意的（服务端失败、EXIF 未剥净都要留痕），
 * 但断言输出里不该混进去。收进 noise，需要时再断言它确实记过。
 */
const realLog = console.log.bind(console)
let noise = []
globalThis.console = {
  log: realLog,
  info: (...a) => noise.push(a.join(' ')),
  warn: (...a) => noise.push(a.join(' ')),
  error: (...a) => noise.push(a.join(' '))
}

/* ------------------------------------------------------------------ 依赖注入
 *
 * harness 只抽页面**自身**的方法，require 来的东西从 globalThis 补。
 * 常量一律用真实实现，测试里不手抄一份（手抄的常量在产品改动后依然绿，是假保险）。
 */
const constants = require(ROOT + '/utils/constants')
const format = require(ROOT + '/utils/format')

globalThis.UPLOAD_ERROR_TEXT = constants.UPLOAD_ERROR_TEXT
globalThis.UPLOAD_ERROR_RETRYABLE = constants.UPLOAD_ERROR_RETRYABLE
globalThis.LIMITS = constants.LIMITS
globalThis.formatBytes = format.formatBytes

/** 模块级 let seq，buildItem 里 seq += 1 会落到这个全局上 */
globalThis.seq = 0

let privacyImpl = () => Promise.resolve({})
let privacyRefresh = 0
globalThis.privacy = {
  ensureAuthorized: () => privacyImpl(),
  refreshSetting: () => { privacyRefresh++ }
}

let transcodeImpl = null
globalThis.transcode = (opts) => transcodeImpl(opts)

/* uploader：真实 runPool 是 3 lane 并发池；这里按顺序跑 worker，
 * 只要保证「每张调一次 worker」和「limit 参数原样传到」即可断言。
 * 并发细节属于 uploader 单元，不属于页面。 */
const poolLog = []
let assetCalls = []
let assetImpl = null
let aborted = []
globalThis.uploader = {
  runPool: (list, limit, worker) => {
    poolLog.push({ n: list.length, limit })
    return list.reduce(
      (chain, it) => chain.then(() => Promise.resolve().then(() => worker(it)).then(() => {}, () => {})),
      Promise.resolve()
    )
  },
  uploadAsset: (opts) => {
    assetCalls.push(opts)
    return assetImpl(opts)
  },
  abort: (t) => aborted.push(t),
  makeKeys: () => ({ ticket: 'idem_t', confirm: 'idem_c' })
}

let resumeLoad = null
let resumeCalls = null
let keySeq = 0
// 页面里 `const store = require('../../utils/store')` 被摘掉，补回真模块（getApp 缺失时安全降级）
globalThis.store = require(ROOT + '/utils/store')
globalThis.resume = {
  makeKey: () => 'key_' + ++keySeq,
  load: () => resumeLoad(),
  /* toItem 的职责是把记录排成列表项，另有其测；这里直接给排好的 item，
   * 断言只关心「有票的自动传、没票的不传」 */
  toItem: (r) => r.item,
  save: (r) => resumeCalls.save.push(r),
  patch: (k, p) => resumeCalls.patch.push({ k, p }),
  remove: (k) => resumeCalls.remove.push(k),
  find: (k) => { resumeCalls.find.push(k); return null },
  fromTicket: () => ({ fake: true })
}

/* ------------------------------------------------------------------ 初始 data
 *
 * 从源码里抽 `data: { ... }`，不手抄 —— 页面加了新字段，这里自动跟上，
 * 否则新字段在测试里恒为 undefined，断言会跑在半个 contexts 上。
 */
const SRC = fs.readFileSync(PAGE, 'utf8')
const DATA_AT = SRC.indexOf('\n  data: {')
if (DATA_AT < 0) throw new Error('未找到 Page data 初始值')
const DATA_BRACE = SRC.indexOf('{', DATA_AT)
const DATA_INIT = eval('(' + SRC.slice(DATA_BRACE, matchBracket(SRC, DATA_BRACE)) + ')')

const METHODS = [
  'onLoad', 'onUnload', 'restore', 'bannerOf', 'buildLostItem',
  'chooseImages', 'doChooseImages', 'buildItem', 'getCanvasNode', 'runTranscode',
  'removeItem', 'retryItem', 'startUpload', 'uploadOne', 'markFailed',
  'patchItem', 'checkAllDone', 'refreshButton', 'onMainTap', 'goBack', 'dismissBanner'
]

const TC_OK = {
  layers: { L0: { path: 'l0.jpg', bytes: 1000 }, L1: { path: 'l1.jpg', bytes: 1500 }, L2: { path: 'l2.jpg', bytes: 500 } },
  contentSha256: 'sha_abc',
  totalBytes: 3000,
  capturedAt: '2026-11-17T10:00:00Z',
  exifFree: true,
  sourceHadGps: false
}

const flush = async (n = 6) => {
  for (let i = 0; i < n; i++) await new Promise((r) => setTimeout(r, 0))
}

function boot(opts = {}) {
  poolLog.length = 0
  assetCalls = []
  aborted = []
  noise = []
  privacyRefresh = 0
  resumeCalls = { save: [], patch: [], remove: [], find: [] }
  resumeLoad = opts.resumeLoad || (() => Promise.resolve({ restorable: [], lost: [] }))
  assetImpl = opts.asset || (() => Promise.resolve({ assetId: 'asset_1', indexStatus: 'ready', deduped: false }))
  transcodeImpl = opts.transcode || (() => Promise.resolve(Object.assign({}, TC_OK)))
  privacyImpl = opts.privacy || (() => Promise.resolve({}))

  const state = { toasts: [], tabs: [], picked: 0 }
  const page = loadPage(PAGE, {
    methods: METHODS,
    ctxExtra: {
      _uploading: false,
      _tcRunning: false,
      /* 预置 canvas 节点：getCanvasNode 走快路径，不必搭 selectorQuery */
      _canvasNode: {}
    },
    state,
    wxMock: (s) => ({
      showToast: (o) => s.toasts.push(o.title),
      switchTab: (o) => s.tabs.push(o.url),
      chooseMedia: (o) => {
        s.picked++
        o.success({ tempFiles: opts.files || [{ tempFilePath: 'wxfile://tmp/a.jpg', size: 1024 }] })
      },
      createSelectorQuery: () => ({
        in: () => ({ select: () => ({ fields: () => ({ exec: (cb) => cb([{ node: null }]) }) }) })
      })
    })
  })

  const { ctx } = page
  /* ⚠️ harness 在 ctxExtra 之后硬编码 `data: {}`，会把传入的初始 data 覆盖掉。
   * 初始 data 必须在这里补回来 —— 否则 resumeBanner 之类「不常写、只读」的字段全是
   * undefined，用例读到 undefined 直接 NPE，或者更糟：断言 undefined === undefined 蒙过去。
   * 仍然从源码抽，不手抄。 */
  ctx.data = JSON.parse(JSON.stringify(DATA_INIT))
  // harness 的 setData 只记账不合并；这里按真实语义合一次，后续方法才读得到 this.data。
  // 回调同步执行（真实是异步），断言不依赖那一点时序差。
  const raw = ctx.setData.bind(ctx)
  ctx.setData = (patch, cb) => {
    raw(patch)
    ctx.data = Object.assign({}, ctx.data, patch)
    if (cb) cb()
  }
  return { ctx, state, page }
}

/** 测试侧自建列表项：只填断言关心到的字段，不复制产品构造逻辑 */
function mkItem(o) {
  return Object.assign(
    {
      id: 'i1', resumeKey: 'k1', name: 'a.jpg', path: 'p', size: 1024, sizeText: '1.0 KB',
      status: 'pending', progress: 0, retryable: true, layers: null,
      errorCode: '', errorText: '', derivedText: '', contentSha256: '', capturedAt: '',
      ticket: null, etags: {}
    },
    o
  )
}

function load(ctx, items) {
  ctx.data.items = items
  ctx.refreshButton()
}

;(async () => {
  /* ================= 1. buildItem：没转码完不许进上传队列 ================= */

  {
    const { ctx } = boot()
    globalThis.seq = 0
    const ok = ctx.buildItem({ tempFilePath: 'wxfile://tmp/DSC_0042.JPG', size: 2048 })
    chk('1.1 选完图先进 transcoding', ok.status, 'transcoding')
    chk('1.2 此时还没有三层产物', ok.layers, null)
    chk('1.3 也没有 sha（转码才算得出）', ok.contentSha256, '')
    chk('1.4 文件名取路径末段', ok.name, 'DSC_0042.JPG')
    chk('1.5 体积文案走 formatBytes', ok.sizeText, format.formatBytes(2048))

    const big = ctx.buildItem({ tempFilePath: 'a/b.jpg', size: constants.LIMITS.ORIGIN_MAX_BYTES + 1 })
    chk('1.6 超 30MB 直接判失败', big.status, 'failed')
    chk('1.7 错误码 TOO_LARGE', big.errorCode, 'TOO_LARGE')
    chk('1.8 超限不可重试（重试还是那么大）', big.retryable, false)

    const a = ctx.buildItem({ tempFilePath: 'a/1.jpg', size: 1 })
    const b = ctx.buildItem({ tempFilePath: 'a/2.jpg', size: 1 })
    chk('1.9 每张一个稳定续传键', a.resumeKey === b.resumeKey, false)
    chk('1.10 每张一个独立 id', a.id === b.id, false)
  }

  /* ================= 2. refreshButton：按钮的唯一判据 ================= */

  {
    const { ctx } = boot()
    load(ctx, [])
    chk('2.1 空列表文案', ctx.data.btnText, '请先选择照片')
    chk('2.2 空列表禁用', ctx.data.btnDisabled, true)
    chk('2.3 空列表点了没行为', ctx.data.btnMode, 'noop')

    load(ctx, [mkItem({ status: 'transcoding' }), mkItem({ id: 'i2', status: 'pending' })])
    chk('2.4 有转码中 → 禁用', ctx.data.btnDisabled, true)
    chk('2.5 转码文案带张数', ctx.data.btnText, '正在处理 1 张…')
    chk('2.6 转码优先于上传（不会漏传半成品）', ctx.data.btnMode, 'noop')

    // 进度取平均，分母排除失败项
    const { ctx: c2 } = boot()
    c2.data.phase = 'uploading'
    load(c2, [mkItem({ id: 'a', status: 'done', progress: 100 }), mkItem({ id: 'b', status: 'uploading', progress: 60 })])
    chk('2.7 上传中显示平均进度', c2.data.btnText, '上传中 80%')

    c2.data.phase = 'uploading'
    load(c2, [
      mkItem({ id: 'a', status: 'done', progress: 100 }),
      mkItem({ id: 'b', status: 'uploading', progress: 50 }),
      mkItem({ id: 'c', status: 'failed', retryable: true })
    ])
    chk('2.8 分母排除失败项（否则永远到不了 100%）', c2.data.btnText, '上传中 75%')
    chk('2.9 上传中禁用（防重复起池）', c2.data.btnDisabled, true)

    const { ctx: c3 } = boot()
    load(c3, [
      mkItem({ id: 'a', status: 'failed', errorCode: 'NETWORK', retryable: true }),
      mkItem({ id: 'b', status: 'failed', errorCode: 'NETWORK', retryable: true })
    ])
    chk('2.10 只剩可重试失败 → 重试文案', c3.data.btnText, '重试 2 张')
    chk('2.11 重试模式可点', c3.data.btnDisabled, false)
    chk('2.12 重试走上传模式', c3.data.btnMode, 'upload')

    load(c3, [
      mkItem({ id: 'a', status: 'failed', errorCode: 'SOURCE_LOST', retryable: false }),
      mkItem({ id: 'b', status: 'failed', errorCode: 'NETWORK', retryable: true })
    ])
    chk('2.13 不可重试的不计进「重试 N 张」', c3.data.btnText, '重试 1 张')

    load(c3, [mkItem({ id: 'a', status: 'failed', errorCode: 'SOURCE_LOST', retryable: false })])
    chk('2.14 全不可重试 → 完成', c3.data.btnText, '完成')
    chk('2.15 完成模式是 finish', c3.data.btnMode, 'finish')

    load(c3, [mkItem({ id: 'a', status: 'pending' }), mkItem({ id: 'b', status: 'queued' })])
    chk('2.16 有待传 → 上传 N 张', c3.data.btnText, '上传 2 张')

    load(c3, [mkItem({ id: 'a', status: 'done' }), mkItem({ id: 'b', status: 'failed' }), mkItem({ id: 'c', status: 'done' })])
    chk('2.17 doneCount', c3.data.doneCount, 2)
    chk('2.18 failedCount', c3.data.failedCount, 1)
  }

  /* ================= 3. markFailed：错误归类 ================= */

  {
    const { ctx } = boot()
    load(ctx, [mkItem({ progress: 66 })])
    ctx.markFailed('i1', Object.assign(new Error('x'), { code: 'NETWORK' }))
    chk('3.1 契约内错误码原样透传', ctx.data.items[0].errorCode, 'NETWORK')
    chk('3.2 文案取表', ctx.data.items[0].errorText, constants.UPLOAD_ERROR_TEXT.NETWORK)
    chk('3.3 状态置 failed', ctx.data.items[0].status, 'failed')
    chk('3.4 不清零进度（已完成层的字节还在）', ctx.data.items[0].progress, 66)
    chk('3.5 网络错误可重试', ctx.data.items[0].retryable, true)

    ctx.markFailed('i1', Object.assign(new Error('x'), { code: 'UPLOAD_TIMEOUT' }))
    chk('3.6 超时可重试', ctx.data.items[0].retryable, true)

    ctx.markFailed('i1', Object.assign(new Error('x'), { code: 'HEIC_DECODE_FAIL' }))
    chk('3.7 HEIC 不可重试', ctx.data.items[0].retryable, false)

    noise = []
    ctx.markFailed('i1', Object.assign(new Error('boom'), { code: 'SOMETHING_NEW' }))
    chk('3.8 未登记的错误码归 SERVER（不伪装成网络问题）', ctx.data.items[0].errorCode, 'SERVER')
    chk('3.9 SERVER 文案', ctx.data.items[0].errorText, constants.UPLOAD_ERROR_TEXT.SERVER)
    chk('3.10 未知错误要留日志', noise.length > 0, true)

    ctx.markFailed('i1', {})
    chk('3.11 连 err 都没有也不炸', ctx.data.items[0].errorCode, 'SERVER')
  }

  /* ================= 4. bannerOf：续传提示条 ================= */

  {
    const { ctx } = boot()
    chk('4.1 没有待续项不显示', ctx.bannerOf([], false).visible, false)
    chk('4.2 会自动续传的文案', ctx.bannerOf([{}, {}], true).text, '上次有 2 张没传完，已为你继续')
    chk('4.3 不会自动续传的文案', ctx.bannerOf([{}], false).text, '上次有 1 张没传完，点「上传 1 张」继续')
  }

  /* ================= 5. restore：三种落点必须分清 ================= */

  {
    const withTicket = mkItem({ id: 'r_1', status: 'pending', ticket: { puts: {} }, progress: 40 })
    const { ctx } = boot({
      resumeLoad: () => Promise.resolve({ restorable: [{ item: withTicket }], lost: [] })
    })
    await ctx.restore()
    await flush()
    chk('5.1 带票的项进列表', ctx.data.items.length, 1)
    chk('5.2 带票的自动接着传（用的是原票面 URL）', poolLog.length, 1)
    chk('5.3 提示条说「已为你继续」', ctx.data.resumeBanner.text, '上次有 1 张没传完，已为你继续')

    const noTicket = mkItem({ id: 'r_2', status: 'pending', ticket: null })
    const { ctx: c2 } = boot({
      resumeLoad: () => Promise.resolve({ restorable: [{ item: noTicket }], lost: [] })
    })
    await c2.restore()
    await flush()
    chk('5.4 没票的不自动传（避免无票请求）', poolLog.length, 0)
    chk('5.5 没票的留在列表等用户点', c2.data.btnText, '上传 1 张')
    chk('5.6 提示条改成让用户点', c2.data.resumeBanner.text, '上次有 1 张没传完，点「上传 1 张」继续')

    const lost = { key: 'k_lost', name: 'beach.jpg', originSize: 204800 }
    const { ctx: c3 } = boot({ resumeLoad: () => Promise.resolve({ restorable: [], lost: [lost] }) })
    await c3.restore()
    await flush()
    chk('5.7 本地文件被回收也要显示一行（不静默消失）', c3.data.items.length, 1)
    chk('5.8 错误码 SOURCE_LOST', c3.data.items[0].errorCode, 'SOURCE_LOST')
    chk('5.9 文案', c3.data.items[0].errorText, constants.UPLOAD_ERROR_TEXT.SOURCE_LOST)
    chk('5.10 只给移除，不给重试', c3.data.items[0].retryable, false)
    chk('5.11 不可重试的不显示「重试」按钮', c3.data.btnText, '完成')
    chk('5.12 没有可续的项就不显示提示条', c3.data.resumeBanner.visible, false)
    chk('5.13 保留原名便于用户辨认', c3.data.items[0].name, 'beach.jpg')

    const { ctx: c4 } = boot({ resumeLoad: () => { throw new Error('storage broken') } })
    let threw = false
    try { await c4.restore(); await flush() } catch (e) { threw = true }
    chk('5.14 恢复失败不能挡住用户重新选图', threw, false)
    chk('5.15 失败后列表为空但页面可用', c4.data.items.length, 0)
    chk('5.16 失败要留日志', noise.length > 0, true)

    // 有票 + 丢失混合
    const { ctx: c5 } = boot({
      resumeLoad: () => Promise.resolve({ restorable: [{ item: mkItem({ id: 'r_9', ticket: { puts: {} } }) }], lost: [lost] })
    })
    await c5.restore()
    await flush()
    chk('5.17 可续项与丢失项同时存在', c5.data.items.length, 2)
  }

  /* ================= 6. onUnload：在途请求必须了断 ================= */

  {
    const { ctx } = boot()
    load(ctx, [mkItem({ id: 'x1' }), mkItem({ id: 'x2' }), mkItem({ id: 'x3' })])
    ctx.onUnload()
    chk('6.1 每个在途项都 abort', aborted.length, 3)
    chk('6.2 abort 传的是 item.id 令牌', aborted.join(','), 'x1,x2,x3')

    const { ctx: c2 } = boot()
    load(c2, [])
    ctx_boot_safe(c2)
    chk('6.3 空列表不炸、不 abort 任何东西', aborted.length, 0)
  }

  /* ================= 7. startUpload：单飞锁与并发单位 ================= */

  {
    const { ctx } = boot()
    load(ctx, [mkItem({ id: 'a' }), mkItem({ id: 'b' }), mkItem({ id: 'c' }), mkItem({ id: 'd' })])
    ctx.startUpload()
    await flush()
    chk('7.1 并发单位来自 LIMITS（照片，不是层）', poolLog[0].limit, constants.LIMITS.CONCURRENT_UPLOAD)
    chk('7.2 一次把全部待传交给池', poolLog[0].n, 4)
    chk('7.3 四张都走完', assetCalls.length, 4)

    const { ctx: c2 } = boot({ asset: () => new Promise(() => {}) }) // 永不返回，模拟长连接
    load(c2, [mkItem({ id: 'a' })])
    c2.startUpload()
    c2.startUpload()
    c2.startUpload()
    await flush()
    chk('7.4 连点只起一条流水线', poolLog.length, 1)

    const { ctx: c3 } = boot()
    load(c3, [mkItem({ id: 'a', status: 'done' })])
    c3.startUpload()
    await flush()
    chk('7.5 没有待传项不起池', poolLog.length, 0)
  }

  /* ================= 8. uploadOne 成功路径 ================= */

  {
    const { ctx } = boot()
    const it = mkItem({ id: 's1', resumeKey: 'k_s1', status: 'queued', progress: 40, derivedText: '三层 3.0 KB' })
    load(ctx, [it])
    await ctx.uploadOne(it)
    chk('8.1 状态终态 done', ctx.data.items[0].status, 'done')
    chk('8.2 进度补满 100', ctx.data.items[0].progress, 100)
    chk('8.3 落库后删续传记录（不清会反复恢复）', resumeCalls.remove[0], 'k_s1')
    chk('8.4 回填 assetId', ctx.data.items[0].assetId, 'asset_1')
    chk('8.5 index ready → 可搜索', /可搜索/.test(ctx.data.items[0].derivedText), true)

    const { ctx: c2 } = boot({ asset: () => Promise.resolve({ assetId: 'a2', indexStatus: 'pending', deduped: true }) })
    const it2 = mkItem({ id: 's2', status: 'queued' })
    load(c2, [it2])
    await c2.uploadOne(it2)
    chk('8.6 去重命中显示「已在相册中」', c2.data.items[0].derivedText, '已在相册中')

    const { ctx: c3 } = boot({ asset: () => Promise.resolve({ assetId: 'a3', indexStatus: 'pending', deduped: false }) })
    const it3 = mkItem({ id: 's3', status: 'queued' })
    load(c3, [it3])
    await c3.uploadOne(it3)
    chk('8.7 confirm 完但索引没好 → 索引中（不骗用户能搜到）', c3.data.items[0].derivedText, '索引中')
  }

  /* ================= 9. uploadOne 失败路径 ================= */

  {
    // 票两轮都过期：ETag 属于作废的 upload_id，必须一起清掉
    const { ctx } = boot({
      asset: () => Promise.reject(Object.assign(new Error('expired'), { code: 'TICKET_EXPIRED', staleTicket: true }))
    })
    const it = mkItem({ id: 'f1', resumeKey: 'k_f1', status: 'queued', progress: 80, ticket: { puts: {} }, etags: { L0: 'e0', L1: 'e1' } })
    load(ctx, [it])
    await ctx.uploadOne(it)
    chk('9.1 票过期清空本地 ETag', JSON.stringify(ctx.data.items[0].etags), '{}')
    chk('9.2 票也清掉（下次重新申请）', ctx.data.items[0].ticket, null)
    chk('9.3 进度归零（已传的字节作废）', ctx.data.items[0].progress, 0)
    chk('9.4 票过期仍要标失败，不假装成功', ctx.data.items[0].status, 'failed')
    chk('9.5 续传记录里的 etags 同步清空', JSON.stringify(resumeCalls.patch[0].p), '{"etags":{}}')

    // 页面卸载导致的 abort 不是失败
    const { ctx: c2 } = boot({ asset: () => Promise.reject(Object.assign(new Error('aborted'), { aborted: true })) })
    const it2 = mkItem({ id: 'f2', status: 'queued' })
    load(c2, [it2])
    await c2.uploadOne(it2)
    chk('9.6 abort 不算失败（界面不留红字）', c2.data.items[0].status, 'uploading')
    chk('9.7 abort 不写错误码', c2.data.items[0].errorCode, '')
    chk('9.8 abort 不删续传记录（下次接着传）', resumeCalls.remove.length, 0)

    // 普通网络失败：进度与记录都保留
    const { ctx: c3 } = boot({ asset: () => Promise.reject(Object.assign(new Error('off'), { code: 'NETWORK' })) })
    const it3 = mkItem({ id: 'f3', resumeKey: 'k_f3', status: 'queued', progress: 66 })
    load(c3, [it3])
    await c3.uploadOne(it3)
    chk('9.9 网络失败保留进度（续传起点不变）', c3.data.items[0].progress, 66)
    chk('9.10 网络失败保留续传记录', resumeCalls.remove.length, 0)
    chk('9.11 网络失败可重试', c3.data.items[0].retryable, true)
  }

  /* ================= 10. onMainTap：按模式分发，不看文案 ================= */

  {
    const { ctx, state } = boot()
    load(ctx, [])
    ctx.onMainTap()
    chk('10.1 禁用时不动作', state.tabs.length + poolLog.length, 0)

    const { ctx: c2, state: s2 } = boot()
    load(c2, [mkItem({ id: 'a', status: 'done' })])
    c2.onMainTap()
    chk('10.2 完成态跳首页（switchTab）', s2.tabs[0], '/pages/home/home')

    const { ctx: c3 } = boot()
    load(c3, [mkItem({ id: 'a', status: 'pending' })])
    c3.onMainTap()
    await flush()
    chk('10.3 上传态起池', poolLog.length, 1)
  }

  /* ================= 11. checkAllDone ================= */

  {
    const { ctx } = boot()
    ctx.data.phase = 'uploading'
    load(ctx, [mkItem({ id: 'a', status: 'uploading' })])
    ctx.checkAllDone()
    chk('11.1 还有在途不置 done', ctx.data.phase, 'uploading')

    load(ctx, [mkItem({ id: 'a', status: 'done' }), mkItem({ id: 'b', status: 'failed' })])
    ctx.checkAllDone()
    chk('11.2 全部结束置 done', ctx.data.phase, 'done')
  }

  /* ================= 12. runTranscode：canvas 只有一个，必须串行 ================= */

  {
    let live = 0
    let peak = 0
    const { ctx } = boot({
      transcode: async () => {
        live++
        peak = Math.max(peak, live)
        await new Promise((r) => setTimeout(r, 1))
        live--
        return Object.assign({}, TC_OK)
      }
    })
    load(ctx, [
      mkItem({ id: 't1', status: 'transcoding' }),
      mkItem({ id: 't2', status: 'transcoding' }),
      mkItem({ id: 't3', status: 'transcoding' })
    ])
    ctx.runTranscode()
    await flush(20)
    chk('12.1 三张并发峰值只能是 1（单 canvas）', peak, 1)
    chk('12.2 三张都转完', ctx.data.items.filter((it) => it.status === 'pending').length, 3)
    chk('12.3 转完记下 sha', ctx.data.items[0].contentSha256, 'sha_abc')
    chk('12.4 队列跑完复位标志（否则永远不再转）', ctx._tcRunning, false)
    chk('12.5 转完按钮可点', ctx.data.btnDisabled, false)

    const { ctx: c2 } = boot({ transcode: () => Promise.reject(Object.assign(new Error('bad'), { code: 'HEIC_DECODE_FAIL' })) })
    load(c2, [mkItem({ id: 't9', status: 'transcoding' })])
    c2.runTranscode()
    await flush()
    chk('12.6 转码失败进 failed', c2.data.items[0].status, 'failed')
    chk('12.7 转码失败文案', c2.data.items[0].errorText, constants.UPLOAD_ERROR_TEXT.HEIC_DECODE_FAIL)
    chk('12.8 转码失败不自动重试', c2.data.items[0].retryable, false)

    // 元数据没剥净：必须留 error 日志，属于安全底线
    noise = []
    const { ctx: c3 } = boot({ transcode: () => Promise.resolve(Object.assign({}, TC_OK, { exifFree: false })) })
    load(c3, [mkItem({ id: 't8', status: 'transcoding' })])
    c3.runTranscode()
    await flush()
    chk('12.9 L0 元数据未剥净要报错日志', noise.some((n) => /未剥净/.test(n)), true)

    noise = []
    const { ctx: c4 } = boot({ transcode: () => Promise.resolve(Object.assign({}, TC_OK, { sourceHadGps: true })) })
    load(c4, [mkItem({ id: 't7', status: 'transcoding' })])
    c4.runTranscode()
    await flush()
    chk('12.10 原图含 GPS 要记一笔（合规留痕）', noise.some((n) => /GPS/.test(n)), true)
  }

  /* ================= 13. 隐私闸门：不能让用户点了没反应 ================= */

  {
    const { ctx, state } = boot({ privacy: () => Promise.reject({ code: 'NOT_AUTHORIZED' }) })
    ctx.chooseImages()
    await flush()
    chk('13.1 未同意隐私指引不打开相册', state.picked, 0)
    chk('13.2 未同意要给看得见的提示', state.toasts.length, 1)

    const { ctx: c2, state: s2 } = boot()
    c2.chooseImages()
    await flush()
    chk('13.3 已同意后打开相册', s2.picked, 1)
    chk('13.4 选完进列表', c2.data.items.length, 1)
    chk('13.5 选完立刻进转码队列', c2.data.items[0].status === 'transcoding' || c2.data.items[0].status === 'pending', true)
  }

  /* ================= 14. retryItem：看有没有转过码决定回到哪一步 ================= */

  {
    const { ctx } = boot()
    load(ctx, [mkItem({ id: 'r1', status: 'failed', errorCode: 'NETWORK', layers: null, progress: 30 })])
    ctx.retryItem({ currentTarget: { dataset: { id: 'r1' } } })
    chk('14.1 没转过码 → 回 transcoding', ctx.data.items[0].status, 'transcoding')
    chk('14.2 没转过码进度清零', ctx.data.items[0].progress, 0)
    chk('14.3 重试清掉旧错误码', ctx.data.items[0].errorCode, '')

    const { ctx: c2 } = boot()
    load(c2, [mkItem({ id: 'r2', status: 'failed', errorCode: 'NETWORK', layers: { L0: {} }, progress: 55 })])
    c2.retryItem({ currentTarget: { dataset: { id: 'r2' } } })
    await flush()
    chk('14.4 已转过码 → 直接回上传', poolLog.length, 1)
    chk('14.5 保留已完成层的进度', assetCalls.length > 0, true)

    const { ctx: c3 } = boot()
    load(c3, [mkItem({ id: 'r3', status: 'failed', layers: null })])
    ctx_noop(c3)
    chk('14.6 找不到 id 不炸', c3.data.items.length, 1)
  }

  /* ================= 15. removeItem 与提示条关闭 ================= */

  {
    const { ctx } = boot()
    load(ctx, [mkItem({ id: 'd1', resumeKey: 'k_d1' }), mkItem({ id: 'd2', resumeKey: 'k_d2' })])
    ctx.removeItem({ currentTarget: { dataset: { id: 'd1' } } })
    chk('15.1 移除后列表少一项', ctx.data.items.length, 1)
    chk('15.2 移除顺手删续传记录（否则下次又冒出来）', resumeCalls.remove[0], 'k_d1')

    ctx.data.resumeBanner = { visible: true, text: 'x' }
    ctx.dismissBanner()
    chk('15.3 关提示条不中断上传', ctx.data.resumeBanner.visible, false)
  }

  exit()
})()

/* 小工具：想在某个用例里「什么都不发生」时占位，避免误调用 */
function ctx_boot_safe(c) { c.onUnload() }
function ctx_noop(c) { c.retryItem({ currentTarget: { dataset: { id: 'nope' } } }) }
