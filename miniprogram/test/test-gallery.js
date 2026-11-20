/**
 * gallery 页行为断言
 *
 * 这页的风险全在分页边界：
 *   - 已经有数据时翻页失败，**不能**把整页打成错误态（用户正看着照片，图突然全没了）；
 *   - 没有游标时不能再发请求（会拿到同一页，无限追加重复项）；
 *   - 点击是预览、长按才写命令 —— 两者不能混。
 *
 * 跑法：node test/test-gallery.js
 */
const path = require('path')
const { loadPage, makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const PAGE = path.join(__dirname, '..', 'pages', 'gallery', 'gallery.js')
const ROOT = path.join(__dirname, '..')
const { API } = require(ROOT + '/utils/constants')
const format = require(ROOT + '/utils/format')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 依赖注入 */

let getImpl = null
let getCalls = []
let pushCalls = []
let pushImpl = null
let delCalls = []
let delImpl = null

const realCommand = require(ROOT + '/utils/command')

globalThis.API = API
globalThis.resolveAssetBadge = format.resolveAssetBadge
globalThis.formatRelative = format.formatRelative
globalThis.get = async (p, data) => {
  getCalls.push({ path: p, data })
  return getImpl(data)
}
const store = require(ROOT + '/utils/store')
globalThis.store = store
globalThis.del = async (p) => {
  delCalls.push(p)
  return delImpl(p)
}
globalThis.command = Object.assign({}, realCommand, {
  pushDisplay: async (o) => {
    pushCalls.push(o)
    return pushImpl(o)
  }
})

/* ------------------------------------------------------------------ 装载 */

function asset(i, extra) {
  return Object.assign(
    {
      asset_id: 'a' + i,
      thumb_url: 'http://x/' + i + '.jpg',
      upload_status: 'verified',
      index_status: 'ready',
      created_at: '2026-11-0' + ((i % 9) + 1) + 'T10:00:00Z'
    },
    extra
  )
}

function boot() {
  const state = { toasts: [], previews: [], sheets: [], modals: [], switched: [], stopped: 0, sheetTap: 0 }
  const page = loadPage(PAGE, {
    consts: ['PAGE_SIZE', 'ACTIONS'],
    methods: [
      'onLoad', 'onPullDownRefresh', 'onReachBottom', 'refresh', 'loadMore', 'decorate',
      'retry', 'goUpload', 'onPreview', 'onActions', 'pushDisplay',
      'confirmDelete', 'doDelete', 'dropItem'
    ],
    ctxExtra: { _cursor: null, _loading: false, _deleting: false, _pushing: false },
    state,
    wxMock: (s) => ({
      showToast: (o) => s.toasts.push(o.title),
      previewImage: (o) => s.previews.push(o),
      showActionSheet: (o) => {
        s.sheets.push(o)
        o.success({ tapIndex: s.sheetTap })
      },
      // 不自动回答：确认是真实的用户动作，由用例决定点「删除」还是「取消」
      showModal: (o) => s.modals.push(o),
      showLoading: () => { s.loading = (s.loading || 0) + 1 },
      hideLoading: () => { s.loading = (s.loading || 0) - 1 },
      switchTab: (o) => s.switched.push(o.url),
      stopPullDownRefresh: () => { s.stopped++ }
    })
  })
  const { ctx } = page
  const raw = ctx.setData.bind(ctx)
  ctx.data = { scene: 'loading', items: [], noMore: false, loadingMore: false }
  ctx.setData = (patch) => {
    raw(patch)
    ctx.data = Object.assign({}, ctx.data, patch)
  }
  return { ctx, state, consts: page.consts }
}

;(async () => {
  /* ============ 1. 首屏 ============ */
  getImpl = async () => ({ items: [asset(1), asset(2)], next_cursor: 'c1' })
  let { ctx, state, consts } = boot()
  await ctx.refresh()
  chk('1.1 首屏进 ready', ctx.data.scene, 'ready')
  chk('1.2 拿到两张', ctx.data.items.length, 2)
  chk('1.3 请求带了分页大小', getCalls[0].data.limit, consts.PAGE_SIZE)
  chk('1.4 首屏不带游标', getCalls[0].data.cursor, undefined)
  chk('1.5 有下一页游标 → 还能继续加载', ctx.data.noMore, false)
  chk('1.6 游标存到实例上（不进 data，避免无谓的渲染）', ctx._cursor, 'c1')

  /* ============ 2. 没有游标 ============ */
  getCalls = []
  getImpl = async () => ({ items: [asset(1)], next_cursor: null })
  ;({ ctx, state, consts } = boot())
  await ctx.refresh()
  chk('2.1 一页装下 → noMore', ctx.data.noMore, true)

  getCalls = []
  await ctx.loadMore()
  chk('2.2 到底了就不再发请求（否则同一页无限追加）', getCalls.length, 0)

  /* ============ 3. 翻页 ============ */
  getCalls = []
  getImpl = async (d) =>
    d && d.cursor
      ? { items: [asset(3), asset(4)], next_cursor: null }
      : { items: [asset(1), asset(2)], next_cursor: 'c1' }
  ;({ ctx, state, consts } = boot())
  await ctx.refresh()
  await ctx.loadMore()
  chk('3.1 翻页请求带上次的游标', getCalls[1].data.cursor, 'c1')
  chk('3.2 追加而不是替换', ctx.data.items.length, 4)
  chk('3.3 最后一页 → noMore', ctx.data.noMore, true)
  chk('3.4 底部加载态复位', ctx.data.loadingMore, false)

  /* ============ 4. 在途去重 ============ */
  getCalls = []
  getImpl = async () => ({ items: [asset(1)], next_cursor: 'c9' })
  ;({ ctx, state, consts } = boot())
  ctx._loading = true
  await ctx.loadMore()
  chk('4.1 上一页还在途中时不叠加请求', getCalls.length, 0)
  ctx._loading = false

  /* ============ 5. 已有数据时翻页失败：不能清空 ============ */
  let firstPage = true
  getImpl = async (d) => {
    if (!d || !d.cursor) return { items: [asset(1), asset(2)], next_cursor: 'c1' }
    throw Object.assign(new Error('net'), { code: 'NETWORK' })
  }
  ;({ ctx, state, consts } = boot())
  await ctx.refresh()
  await ctx.loadMore()
  chk('5.1 翻页失败不清空已加载的照片', ctx.data.items.length, 2)
  chk('5.2 场景仍是 ready（不是错误页）', ctx.data.scene, 'ready')
  chk('5.3 用 toast 告诉用户失败', state.toasts[0], '加载失败，请重试')
  chk('5.4 底部加载态必须复位（否则一直转）', ctx.data.loadingMore, false)
  chk('5.5 失败后可再试：游标未被清掉', ctx._cursor, 'c1')

  /* ============ 6. 首屏失败 ============ */
  getImpl = async () => {
    throw Object.assign(new Error('net'), { code: 'NETWORK' })
  }
  ;({ ctx, state, consts } = boot())
  await ctx.refresh()
  chk('6.1 一张都没有时才是错误页', ctx.data.scene, 'error')

  /* ============ 7. 装饰字段 ============ */
  ;({ ctx, state, consts } = boot())
  const decorated = ctx.decorate([
    asset(1, { index_status: 'ready' }),
    asset(2, { index_status: 'queued' })
  ])
  chk('7.1 每项都挂上胶囊文案', decorated.length, 2)
  chk('7.2 已可搜索的胶囊', decorated[0].badgeKey, 'ready')
  // 期望值从真实实现里取：胶囊映射是契约，手抄一份 key 等于给自己发假保险
  chk('7.3 索引中的胶囊与上一条不同', decorated[1].badgeKey, format.resolveAssetBadge({ index_status: 'queued' }).key)
  chk('7.4 相对时间已计算（不显示原始 ISO）', /ISO|T\d\d:/.test(decorated[0].timeText), false)

  /* ============ 8. 预览 ============ */
  ;({ ctx, state, consts } = boot())
  ctx.setData({
    items: [
      Object.assign(asset(1), { thumb_url: 'http://x/1.jpg', timeText: '今天' }),
      Object.assign(asset(2), { thumb_url: '', timeText: '昨天' })
    ]
  })
  ctx.onPreview({ currentTarget: { dataset: { index: 1 } } })
  chk('8.1 点中没图的那张要提示还在处理中', state.toasts[0], '这张照片还在处理中')
  chk('8.2 不能替用户打开别人的图', state.previews.length, 0)

  state.toasts = []
  ctx.onPreview({ currentTarget: { dataset: { index: 0 } } })
  chk('8.3 有图时打开预览', state.previews.length, 1)
  chk('8.4 只把有图的项放进 urls（预览器不接受空地址）', state.previews[0].urls.length, 1)
  chk('8.5 当前项定位到点击的那张', state.previews[0].current, 'http://x/1.jpg')

  /* ============ 9. 长按 → 设为相框画面 ============ */
  ;({ ctx, state, consts } = boot())
  ctx.setData({ items: [Object.assign(asset(1), { badgeText: '可搜索', badgeKey: 'ready', timeText: '今天' })] })
  pushCalls = []
  pushImpl = async () => ({ commandId: 'c1', deviceOnline: true })
  ctx.onActions({ currentTarget: { dataset: { index: 0 } } })
  await new Promise((r) => setTimeout(r, 0))
  chk('9.1 长按弹操作表', state.sheets.length, 1)
  chk('9.2 选了「设为相框当前照片」就下发', pushCalls.length, 1)
  chk('9.3 下发的是这一张', pushCalls[0].assetId, 'a1')

  // 离线排队：文案走 pushedText，不是「设置失败」
  ;({ ctx, state, consts } = boot())
  ctx.setData({ items: [Object.assign(asset(1), { badgeText: '可搜索', badgeKey: 'ready', timeText: '今天' })] })
  pushImpl = async () => ({ commandId: 'c2', deviceOnline: false })
  ctx.onActions({ currentTarget: { dataset: { index: 0 } } })
  await new Promise((r) => setTimeout(r, 0))
  chk('9.4 离线不是失败：提示已排队', state.toasts[0], realCommand.pushedText({ deviceOnline: false }))

  /*
   * 单飞：连点或反复长按会连发多条 show_assets，每条都带新 generation，
   * 设备按序执行 —— 屏上来回翻，用户以为相框坏了。
   */
  ;({ ctx, state, consts } = boot())
  pushCalls = []
  let releasePush = null
  pushImpl = () =>
    new Promise((resolve) => {
      releasePush = resolve
    })
  const first = ctx.pushDisplay({ asset_id: 'a1' })
  const second = ctx.pushDisplay({ asset_id: 'a1' })
  await new Promise((r) => setTimeout(r, 0))
  chk('9.5 在途时第二次点击不发命令', pushCalls.length, 1)
  releasePush({ commandId: 'c3', deviceOnline: true })
  await Promise.all([first, second])
  chk('9.6 收尾后释放锁（不能一次卡死永久禁点）', ctx._pushing, false)

  /* ============ 10. 失败 ============ */
  ;({ ctx, state, consts } = boot())
  ctx.setData({ items: [Object.assign(asset(1), { badgeText: '可搜索', badgeKey: 'ready', timeText: '今天' })] })
  pushImpl = async () => {
    throw Object.assign(new Error('gone'), { code: 'ASSET_NOT_FOUND' })
  }
  await ctx.pushDisplay(ctx.data.items[0])
  chk('10.1 失败文案走统一出口', state.toasts[0], realCommand.describeError({ code: 'ASSET_NOT_FOUND' }).toast)
  chk('10.2 loading 收干净', state.loading, 0)

  /* ============ 11. 空态引导 ============ */
  ;({ ctx, state, consts } = boot())
  ctx.goUpload()
  chk('11.1 空态去传图走 switchTab', state.switched[0], '/pages/upload/upload')

  /* ============ 12. 长按 → 删除 ============ */
  /** 造一页列表：ids 形如 ['a1','a2']，顺手按页面同一套 decorate 挂字段 */
  function prepWith(ids) {
    const b = boot()
    b.ctx.setData({
      items: ids.map((id) =>
        Object.assign(asset(Number(id.slice(1))), { badgeText: '可搜索', badgeKey: 'ready', timeText: '今天' })
      )
    })
    return b
  }

  delCalls = []
  delImpl = async () => ({ asset_id: 'a2', deleted: true })
  ;({ ctx, state, consts } = prepWith(['a1', 'a2', 'a3']))
  state.sheetTap = 1
  ctx.onActions({ currentTarget: { dataset: { index: 1 } } })
  chk('12.1 菜单项就是 ACTIONS 常量（页面和断言不各写一份）', state.sheets[0].itemList.join('|'), consts.ACTIONS.join('|'))
  chk('12.2 破坏性动作排在最后', state.sheets[0].itemList[consts.ACTIONS.length - 1], '从相册删除')
  chk('12.3 选删除先弹确认', state.modals.length, 1)
  chk('12.4 确认之前一个请求都不发', delCalls.length, 0)
  // 删除只改云端，设备本地缓存按容量淘汰 —— 不写这句，用户删完盯着相框会以为没删成功
  chk('12.5 确认文案说明相框上还会留着', state.modals[0].content.indexOf('相框上') >= 0, true)
  chk('12.6 确认按钮用危险色（不与主按钮同色）', state.modals[0].confirmColor, '#D70015')

  state.modals[0].success({ confirm: true, cancel: false })
  await new Promise((r) => setTimeout(r, 0))
  chk('12.7 请求打到被点的那一张', delCalls[0], API.assetDelete('a2'))
  chk('12.8 列表里少一张', ctx.data.items.length, 2)
  chk('12.9 消失的是 a2，不是第一张', ctx.data.items.map((i) => i.asset_id).join(','), 'a1,a3')
  chk('12.10 提示已删除', state.toasts[0], '已删除')
  chk('12.11 loading 收干净', state.loading, 0)

  // 取消：不能因为弹了窗就当成删
  ;({ ctx, state, consts } = prepWith(['a1', 'a2']))
  state.sheetTap = 1
  delCalls = []
  ctx.onActions({ currentTarget: { dataset: { index: 0 } } })
  state.modals[0].success({ confirm: false, cancel: true })
  await new Promise((r) => setTimeout(r, 0))
  chk('12.12 点取消不发请求', delCalls.length, 0)
  chk('12.13 点取消列表不变', ctx.data.items.length, 2)

  // 404：别的成员删过 / 上一次其实成功了只是没收到回执 —— 本地是过期视图，按已删收尾
  ;({ ctx, state, consts } = prepWith(['a1', 'a2']))
  delImpl = async () => {
    throw Object.assign(new Error('gone'), { statusCode: 404, code: 'ASSET_NOT_FOUND' })
  }
  await ctx.doDelete('a2')
  chk('12.14 404 时本地也摘掉（否则这项永远点不动）', ctx.data.items.length, 1)
  chk('12.15 文案是「已经不在了」而不是删除失败', state.toasts[0], '这张已经不在了')
  chk('12.16 404 后单飞锁复位', ctx._deleting, false)

  // 服务端故障：不能乐观地把它从列表里抹掉
  ;({ ctx, state, consts } = prepWith(['a1', 'a2']))
  delImpl = async () => {
    throw Object.assign(new Error('boom'), { statusCode: 500 })
  }
  await ctx.doDelete('a2')
  chk('12.17 服务端故障不移除（列表保留本地真相）', ctx.data.items.length, 2)
  chk('12.18 提示可重试', state.toasts[0], '删除失败，请重试')

  // 单飞：确认框关掉到请求返回之间，用户可以去长按另一张
  ;({ ctx, state, consts } = prepWith(['a1', 'a2']))
  delCalls = []
  let release
  delImpl = () => new Promise((r) => { release = () => r({ deleted: true }) })
  const p1 = ctx.doDelete('a1')
  await ctx.doDelete('a2')
  release()
  await p1
  chk('12.19 一次只删一张（连点不并发删两张）', delCalls.length, 1)
  chk('12.20 只摘掉真正删掉的那张', ctx.data.items.map((i) => i.asset_id).join(','), 'a2')

  // 在途期间列表被下拉刷新整体替换：不能按旧下标去摘，否则删 A 消失 B
  ;({ ctx, state, consts } = prepWith(['a1', 'a2']))
  delImpl = () => new Promise((r) => { release = () => r({ deleted: true }) })
  const p2 = ctx.doDelete('a2')
  ctx.setData({ items: [asset(7), asset(8)] })
  release()
  await p2
  chk('12.21 在途期间列表被替换时不会误摘别的照片', ctx.data.items.length, 2)

  // 删到空：wxml 靠 items.length 切空态，scene 不用变
  ;({ ctx, state, consts } = prepWith(['a1']))
  delImpl = async () => ({ deleted: true })
  await ctx.doDelete('a1')
  chk('12.22 删到空 → 列表为空（wxml 据此切空态）', ctx.data.items.length, 0)

  // 首页的「最近照片」是同一份数据的另一份拷贝，删完必须让首页知道
  const g = { globalData: {} }
  globalThis.getApp = () => g
  ;({ ctx, state, consts } = prepWith(['a1', 'a2']))
  delImpl = async () => ({ deleted: true })
  const before = g.globalData.assetsChangedAt || 0
  await ctx.doDelete('a2')
  chk('12.23 删除后给首页留下「数据已变」标记', (g.globalData.assetsChangedAt || 0) > before, true)

  ;({ ctx, state, consts } = prepWith(['a1', 'a2']))
  delImpl = async () => {
    throw Object.assign(new Error('boom'), { statusCode: 500 })
  }
  const beforeFail = g.globalData.assetsChangedAt || 0
  await ctx.doDelete('a2')
  chk('12.24 删除失败不标记（列表本来就没变）', (g.globalData.assetsChangedAt || 0) > beforeFail, false)

  exit()
})()
