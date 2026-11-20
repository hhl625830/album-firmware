/**
 * home 页行为断言
 *
 * 重点只有一个：**封面图到底取哪一张**。
 * 「相框当前展示」与「最近上传的一张」在「传了图但没推给相框」时完全不同，
 * 取错了用户会对着相框发现小程序在骗他 —— 这种错读代码看不出来，必须断言。
 *
 * 其次是 scene 判定与 30s 刷新节流（节流失效就是反复打接口 + 页面闪）。
 *
 * 跑法：node test/test-home.js
 */
const path = require('path')
const { loadPage, makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const PAGE = path.join(__dirname, '..', 'pages', 'home', 'home.js')
const ROOT = path.join(__dirname, '..')
const { API } = require(ROOT + '/utils/constants')
const format = require(ROOT + '/utils/format')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 依赖注入 */

let householdImpl = null
let assetsImpl = null
let calls = []

globalThis.API = API
globalThis.formatBytes = format.formatBytes
globalThis.resolveAssetBadge = format.resolveAssetBadge
// 页面里 `const store = require('../../utils/store')` 在装配时被摘掉，这里补回真模块
const store = require(ROOT + '/utils/store')
globalThis.store = store
globalThis.get = async (p, data) => {
  calls.push({ path: p, data })
  if (p === API.householdMe) return householdImpl()
  if (p === API.assets) return assetsImpl()
  throw new Error('未预期的请求: ' + p)
}

/* ------------------------------------------------------------------ 装载 */

const CACHE = { count: 12, bytes: 8 * 1024 * 1024 }

function device(extra) {
  return Object.assign(
    { device_id: 'dev_1', name: '客厅相框', online: true, fw: 'v1.0.0', cache: CACHE, now_showing: null },
    extra
  )
}

function boot() {
  const state = { switched: [], navigated: [], toasts: [], stopped: 0 }
  const page = loadPage(PAGE, {
    consts: ['REFRESH_THROTTLE'],
    methods: ['onLoad', 'onShow', 'onPullDownRefresh', 'load', 'applyData', 'goUpload', 'goChat', 'goBind', 'goSettings', 'goAll', 'retry'],
    ctxExtra: { _lastLoadAt: 0, _loading: false },
    state,
    wxMock: (s) => ({
      switchTab: (o) => s.switched.push(o.url),
      navigateTo: (o) => s.navigated.push(o.url),
      showToast: (o) => s.toasts.push(o.title),
      stopPullDownRefresh: () => { s.stopped++ }
    })
  })
  const { ctx } = page
  // harness 的 setData 只记账不合并，这里按真实语义合一次，后续方法才能读到 this.data
  const raw = ctx.setData.bind(ctx)
  ctx.data = {}
  ctx.setData = (patch) => {
    raw(patch)
    ctx.data = Object.assign({}, ctx.data, patch)
  }
  return { ctx, state, consts: page.consts }
}

;(async () => {
  /* ============ 1. scene 判定 ============ */
  householdImpl = async () => ({ devices: [] })
  assetsImpl = async () => ({ items: [] })
  let { ctx, state } = boot()
  await ctx.load(true)
  chk('1.1 没有设备 → unbound', ctx.data.scene, 'unbound')

  householdImpl = async () => ({ devices: [device()], name: '我的家' })
  assetsImpl = async () => ({ items: [{ asset_id: 'a1', thumb_url: 'http://x/a1.jpg', created_at: '2026-11-01T00:00:00Z' }] })
  ;({ ctx, state } = boot())
  await ctx.load(true)
  chk('1.2 有设备 → ready', ctx.data.scene, 'ready')
  chk('1.3 设备名', ctx.data.deviceName, '客厅相框')
  chk('1.4 在线', ctx.data.online, true)
  chk('1.5 缓存张数', ctx.data.cacheCount, '12 张')
  chk('1.6 缓存体积', ctx.data.cacheText, '8.0 MB')

  householdImpl = async () => { throw Object.assign(new Error('boom'), { statusCode: 500 }) }
  ;({ ctx, state } = boot())
  await ctx.load(true)
  chk('1.7 拉取失败 → error（不是空页）', ctx.data.scene, 'error')

  /* ============ 2. 封面图：now_showing 优先 ============ */

  householdImpl = async () => ({
    devices: [device({ now_showing: { asset_id: 'a1', thumb_url: 'http://x/show.jpg', since: '2026-11-02T00:00:00Z' } })]
  })
  assetsImpl = async () => ({ items: [{ asset_id: 'a9', thumb_url: 'http://x/newest.jpg', created_at: '2026-11-03T00:00:00Z' }] })
  ;({ ctx, state } = boot())
  await ctx.load(true)
  chk('2.1 封面取相框正在展示的那张，不是最近上传的', ctx.data.coverUrl, 'http://x/show.jpg')

  // now_showing 为空（从未成功下发过）才退到最近一张
  householdImpl = async () => ({ devices: [device({ now_showing: null })] })
  ;({ ctx, state } = boot())
  await ctx.load(true)
  chk('2.2 从未下发过 → 退到最近一张', ctx.data.coverUrl, 'http://x/newest.jpg')

  // now_showing 有 asset 但缩略图地址为空（对象缺失）→ 仍要能退
  householdImpl = async () => ({ devices: [device({ now_showing: { asset_id: 'a1', thumb_url: '', since: '2026-11-02T00:00:00Z' } })] })
  ;({ ctx, state } = boot())
  await ctx.load(true)
  chk('2.3 展示记录没有缩略图 → 退到最近一张', ctx.data.coverUrl, 'http://x/newest.jpg')

  householdImpl = async () => ({ devices: [device()] })
  assetsImpl = async () => ({ items: [] })
  ;({ ctx, state } = boot())
  await ctx.load(true)
  chk('2.4 一张图都没有 → 空字符串（走占位块）', ctx.data.coverUrl, '')

  /* ============ 3. 列表：胶囊与图片地址原样透传 ============ */
  householdImpl = async () => ({ devices: [device()] })
  assetsImpl = async () => ({
    items: [
      { asset_id: 'a1', thumb_url: 'http://x/a1.jpg', upload_status: 'verified', index_status: 'ready' },
      { asset_id: 'a2', thumb_url: '', upload_status: 'pending', index_status: 'queued' }
    ]
  })
  ;({ ctx, state } = boot())
  await ctx.load(true)
  chk('3.1 两张照片', ctx.data.photos.length, 2)
  chk('3.2 有图那张的地址不动', ctx.data.photos[0].thumb_url, 'http://x/a1.jpg')
  chk('3.3 没有缩略图的项也留在列表里（不静默丢）', !!ctx.data.photos[1].badgeText, true)

  /* ============ 4. 刷新节流 ============ */
  householdImpl = async () => ({ devices: [device()] })
  assetsImpl = async () => ({ items: [] })
  ;({ ctx, state, consts } = boot())
  calls = []
  await ctx.load(false)
  chk('4.1 首屏打两次接口（家庭 + 资产）', calls.length, 2)

  calls = []
  ctx.onShow()
  chk('4.2 30s 内重新 onShow 不打接口', calls.length, 0)

  // 把上次加载时间推到窗口外，模拟用户过了很久回来（阈值读源码，不手抄 30s）
  calls = []
  ctx._lastLoadAt = Date.now() - (consts.REFRESH_THROTTLE + 1000)
  ctx.onShow()
  await new Promise((r) => setTimeout(r, 0))
  chk('4.3 超过窗口后 onShow 会刷新', calls.length, 2)

  /*
   * 4.4/4.5：节流不能被「数据变了」骗过去。
   * 用户删掉一张就返回首页，此时离上次加载才几秒 —— 若照旧走节流，
   * 首页的「最近照片」还挂着那张已删的图，看着就像没删成功。
   */
  const g = { globalData: {} }
  globalThis.getApp = () => g

  calls = []
  ctx._lastLoadAt = Date.now() - 1000
  store.markAssetsChanged()
  ctx.onShow()
  await new Promise((r) => setTimeout(r, 0))
  chk('4.4 30s 窗口内但照片集合变了 → 仍然重拉', calls.length, 2)

  calls = []
  ctx.onShow()
  chk('4.5 变化已被这次加载覆盖后不再重复拉', calls.length, 0)

  /* ============ 4b. 摘要写回 globalData（command.js 读的就是这里） ============ */
  calls = []
  globalThis.getApp = () => g
  g.globalData = {}
  ctx._lastLoadAt = 0
  householdImpl = async () => ({ devices: [device()] })
  await ctx.load(false)
  chk('4.6 拉到摘要后写回 globalData（chat/gallery 靠它省一次 /households/me）', !!(g.globalData.household && g.globalData.household.devices.length), true)

  /* ============ 5. 在途去重 ============ */
  calls = []
  ctx._loading = true
  await ctx.load(false)
  chk('5.1 上一轮还在途时不叠加请求', calls.length, 0)
  ctx._loading = false

  /* ============ 6. 下拉刷新要收掉动画 ============ */
  householdImpl = async () => ({ devices: [device()] })
  assetsImpl = async () => ({ items: [] })
  ;({ ctx, state } = boot())
  await ctx.onPullDownRefresh()
  // onPullDownRefresh 没 return promise（微信不要求），等一个 tick 让 .then 里的收尾跑完
  await new Promise((r) => setTimeout(r, 0))
  chk('6.1 下拉刷新结束时关掉动画（不停会一直转）', state.stopped, 1)

  /* ============ 7. 跳转 ============ */
  ;({ ctx, state } = boot())
  ctx.goUpload()
  ctx.goChat()
  chk('7.1 传图走 switchTab（tab 页不能用 navigateTo）', state.switched[0], '/pages/upload/upload')
  chk('7.2 找照片同理', state.switched[1], '/pages/chat/chat')
  ctx.goBind()
  ctx.goSettings()
  ctx.goAll()
  chk('7.3 配对页', state.navigated[0], '/pages/bind/bind')
  chk('7.4 设置页', state.navigated[1], '/pages/settings/settings')
  chk('7.5 全部照片', state.navigated[2], '/pages/gallery/gallery')

  exit()
})()
