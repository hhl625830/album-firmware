/**
 * chat 页行为断言
 *
 * 这一页最容易错的两处：
 *   1. **默认选中谁** —— 接口给 4 张，用户想推的常常不是第一张，选中必须是显式状态；
 *   2. **推送成功后按钮就该锁死** —— 不锁，用户连点会把相框刷成幻灯片。
 *
 * `command` 模块只替换有副作用的三个函数（pushDisplay / ensureDevice / resetCache），
 * `toastFor` / `pushedText` / `describeError` 直接用真实实现 —— 文案手抄一份就等于没测。
 *
 * 跑法：node test/test-chat.js
 */
const path = require('path')
const { loadPage, makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const PAGE = path.join(__dirname, '..', 'pages', 'chat', 'chat.js')
const ROOT = path.join(__dirname, '..')
const { API } = require(ROOT + '/utils/constants')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 依赖注入 */

let pushCalls = []
let pushImpl = null
let resetCount = 0
let posts = []
let postImpl = null

const realCommand = require(ROOT + '/utils/command')

globalThis.API = API
globalThis.command = Object.assign({}, realCommand, {
  ensureDevice: async () => ({ deviceId: 'dev_1', name: '相框', online: true }),
  pushDisplay: async (o) => {
    pushCalls.push(o)
    return pushImpl(o)
  },
  resetCache: () => {
    resetCount++
  }
})
globalThis.post = async (p, body) => {
  posts.push({ path: p, body })
  return postImpl(p, body)
}

/* ------------------------------------------------------------------ 装载 */

const ITEMS = [
  { asset_id: 'a1', thumb_url: 'http://x/1.jpg' },
  { asset_id: 'a2', thumb_url: 'http://x/2.jpg' }
]

function boot() {
  const state = { loading: 0, toasts: [], modals: [] }
  const page = loadPage(PAGE, {
    consts: ['turnSeq'],
    fns: ['decorate'],
    methods: ['onLoad', 'onInput', 'useSuggest', 'send', 'normalizeReply', 'selectPhoto', 'updateTurn', 'scrollToBottom', 'setCurrent'],
    ctxExtra: { _pushing: false },
    state,
    wxMock: (s) => ({
      showLoading: () => { s.loading++ },
      hideLoading: () => { s.loading-- },
      showToast: (o) => s.toasts.push(o.title),
      showModal: (o) => s.modals.push(o)
    })
  })
  const { ctx } = page
  const raw = ctx.setData.bind(ctx)
  ctx.data = { inputValue: '', sending: false, turns: [], scrollTarget: '', suggests: [] }
  ctx.setData = (patch, cb) => {
    raw(patch)
    ctx.data = Object.assign({}, ctx.data, patch)
    if (typeof cb === 'function') cb()
  }
  return { ctx, state, fns: page.fns }
}

/** 页面里 decorate 是顶层函数，测试也用同一个，避免两边算法漂移 */
let decorate

/**
 * 造一条已出结果的对话轮次。
 * reply 必须过一遍 decorate —— 页面里 setData 存的都是装饰后的对象，
 * 直接塞裸 reply 会让 btnDisabled 变成 undefined，测出来的是不存在的状态。
 */
function turnWith(replyOverride) {
  const raw = Object.assign(
    {
      status: 'matched',
      degraded: false,
      items: ITEMS,
      turnId: 'turn_srv_1',
      selected: 'a1',
      pushedAssetId: '',
      pushOffline: false
    },
    replyOverride
  )
  return { id: 'turn_1', text: '在海边拍的', pending: false, reply: decorate(raw) }
}

;(async () => {
  let { ctx, state, fns } = boot()
  decorate = fns.decorate

  /* ============ 1. 结果归一化 ============ */
  const five = ctx.normalizeReply({
    turn_id: 't1',
    result: {
      status: 'matched',
      items: [1, 2, 3, 4, 5].map((i) => ({ asset_id: 'a' + i, thumb_url: 'u' + i }))
    }
  })
  chk('1.1 接口多给也只用 4 张（结果卡是 4 格）', five.items.length, 4)
  chk('1.2 默认选中第一张', five.selected, 'a1')
  chk('1.3 尚未推送', five.pushedAssetId, '')

  const empty = ctx.normalizeReply({ result: { status: 'not_found', items: [] } })
  chk('1.4 没结果时没有选中项（按钮不能可点）', empty.selected, '')

  const degraded = ctx.normalizeReply({ degraded_from: 'vision', result: { status: 'matched', items: ITEMS } })
  chk('1.5 降级仍展示结果', degraded.items.length, 2)
  chk('1.6 降级要标记（界面加提示条）', degraded.degraded, true)

  const ambiguous = ctx.normalizeReply({ result: { status: 'ambiguous', items: ITEMS } })
  chk('1.7 状态原样透传', ambiguous.status, 'ambiguous')

  /* ============ 2. 按钮文案：一张 vs 多张 ============ */
  const one = decorate({ status: 'matched', items: [ITEMS[0]], selected: 'a1', pushedAssetId: '', turnId: 't' })
  chk('2.1 只有一张时不提示「点选」', one.countText, '共 1 张')

  const two = decorate({ status: 'matched', items: ITEMS, selected: 'a1', pushedAssetId: '', turnId: 't' })
  chk('2.2 多张才提示可点选', two.countText, '共 2 张 · 点选一张')
  chk('2.3 未推送时可点', two.btnDisabled, false)

  /* ============ 3. 完成态 ============ */
  const doneOnline = decorate({ status: 'matched', items: ITEMS, selected: 'a1', pushedAssetId: 'a1', turnId: 't', pushOffline: false })
  chk('3.1 在线推送成功 → 已设为', doneOnline.btnText, '已设为相框当前照片')
  chk('3.2 完成后按钮禁用（防连点刷屏）', doneOnline.btnDisabled, true)

  const doneOffline = decorate({ status: 'matched', items: ITEMS, selected: 'a1', pushedAssetId: 'a1', turnId: 't', pushOffline: true })
  chk('3.3 离线排队不能说「已设为」（相框还没亮）', doneOffline.btnText, '已排队，等相框上线')

  /* ============ 4. 换选 ============ */
  ;({ ctx, state, fns } = boot())
  decorate = fns.decorate
  ctx.setData({ turns: [turnWith({})] })
  ctx.selectPhoto({ currentTarget: { dataset: { turn: 'turn_1', id: 'a2' } } })
  chk('4.1 点第二张换选中', ctx.data.turns[0].reply.selected, 'a2')
  chk('4.2 换选后可点', ctx.data.turns[0].reply.btnDisabled, false)

  // 已推送 a1，用户切到 a2 又切回 a1：a1 仍是完成态
  ctx.setData({ turns: [turnWith({ pushedAssetId: 'a1' })] })
  ctx.selectPhoto({ currentTarget: { dataset: { turn: 'turn_1', id: 'a2' } } })
  chk('4.3 从已推送那张切走 → 恢复可点', ctx.data.turns[0].reply.btnDisabled, false)
  ctx.selectPhoto({ currentTarget: { dataset: { turn: 'turn_1', id: 'a1' } } })
  chk('4.4 切回已推送那张 → 又是完成态', ctx.data.turns[0].reply.btnDisabled, true)
  chk('4.5 文案同步回完成态', ctx.data.turns[0].reply.btnText, '已设为相框当前照片')

  /* ============ 5. 推送成功（在线） ============ */
  ;({ ctx, state, fns } = boot())
  decorate = fns.decorate
  ctx.setData({ turns: [turnWith({})] })
  pushCalls = []
  pushImpl = async () => ({ commandId: 'c1', deviceOnline: true })
  await ctx.setCurrent({ currentTarget: { dataset: { turn: 'turn_1' } } })
  chk('5.1 只发一条命令', pushCalls.length, 1)
  chk('5.2 带上当前选中的 asset', pushCalls[0].assetId, 'a1')
  chk('5.3 带上 turn_id 便于串链路', pushCalls[0].turnId, 'turn_srv_1')
  chk('5.4 loading 收干净', state.loading, 0)
  chk('5.5 按钮转完成态', ctx.data.turns[0].reply.btnText, '已设为相框当前照片')

  /* ============ 6. 推送成功（离线） ============ */
  ;({ ctx, state, fns } = boot())
  decorate = fns.decorate
  ctx.setData({ turns: [turnWith({})] })
  pushImpl = async () => ({ commandId: 'c2', deviceOnline: false })
  await ctx.setCurrent({ currentTarget: { dataset: { turn: 'turn_1' } } })
  chk('6.1 离线不算失败：按钮转「已排队」', ctx.data.turns[0].reply.btnText, '已排队，等相框上线')
  chk('6.2 离线也要提示（用户得知道相框没亮）', state.toasts[0], '相框当前离线，联网后会自动显示')

  /* ============ 7. 连点只发一条 ============ */
  ;({ ctx, state, fns } = boot())
  decorate = fns.decorate
  ctx.setData({ turns: [turnWith({})] })
  pushCalls = []
  let release
  pushImpl = () => new Promise((r) => { release = () => r({ commandId: 'c3', deviceOnline: true }) })
  const p1 = ctx.setCurrent({ currentTarget: { dataset: { turn: 'turn_1' } } })
  const p2 = ctx.setCurrent({ currentTarget: { dataset: { turn: 'turn_1' } } })
  release()
  await Promise.all([p1, p2])
  chk('7.1 在途期间第二次点击被挡', pushCalls.length, 1)

  /* ============ 8. 完成态再点不发 ============ */
  ;({ ctx, state, fns } = boot())
  decorate = fns.decorate
  ctx.setData({ turns: [turnWith({ pushedAssetId: 'a1' })] })
  pushCalls = []
  pushImpl = async () => ({ commandId: 'c4', deviceOnline: true })
  await ctx.setCurrent({ currentTarget: { dataset: { turn: 'turn_1' } } })
  chk('8.1 已经推过的那张不再发命令', pushCalls.length, 0)

  /* ============ 9. 失败分支 ============ */
  ;({ ctx, state, fns } = boot())
  decorate = fns.decorate
  ctx.setData({ turns: [turnWith({})] })
  resetCount = 0
  pushImpl = async () => {
    throw Object.assign(new Error('gone'), { code: 'DEVICE_NOT_FOUND' })
  }
  await ctx.setCurrent({ currentTarget: { dataset: { turn: 'turn_1' } } })
  chk('9.1 失败要清设备缓存（否则下次还用已解绑的 device_id）', resetCount, 1)
  chk('9.2 失败后按钮仍可点（可重试）', ctx.data.turns[0].reply.btnDisabled, false)
  chk('9.3 失败文案走 describeError 统一出口', state.toasts[0], realCommand.describeError({ code: 'DEVICE_NOT_FOUND' }).toast)
  chk('9.4 失败后锁要复位', ctx._pushing, false)

  /* ============ 10. 发送 ============ */
  ;({ ctx, state, fns } = boot())
  posts = []
  postImpl = async () => ({ turn_id: 'srv_1', result: { status: 'matched', items: ITEMS } })
  ctx.setData({ inputValue: '   ' })
  await ctx.send()
  chk('10.1 空白输入不发请求', posts.length, 0)

  ctx.setData({ inputValue: '在海边拍的' })
  await ctx.send()
  chk('10.2 top_k 固定 4（与结果卡格数一致）', posts[0].body.top_k, 4)
  chk('10.3 输入模态是文字', posts[0].body.input_modality, 'text')
  chk('10.4 发送后清空输入框', ctx.data.inputValue, '')
  chk('10.5 结果落到轮次里', ctx.data.turns[0].reply.items.length, 2)
  chk('10.6 发送中标记复位', ctx.data.sending, false)

  postImpl = async () => {
    throw Object.assign(new Error('net'), { code: 'NETWORK' })
  }
  ctx.setData({ inputValue: '再来一次' })
  await ctx.send()
  chk('10.7 失败落成 error 态（不是空结果，文案要区分）', ctx.data.turns[1].reply.status, 'error')

  /* ============ 11. 建议词点击即发送 ============ */
  ;({ ctx, state, fns } = boot())
  posts = []
  postImpl = async () => ({ turn_id: 's2', result: { status: 'not_found', items: [] } })
  ctx.useSuggest({ currentTarget: { dataset: { text: '全家福' } } })
  await new Promise((r) => setTimeout(r, 0))
  chk('11.1 点建议词直接发出', posts.length, 1)
  chk('11.2 用的是建议词内容', posts[0].body.text, '全家福')

  /* ============ 12. 页面已销毁后晚到的回调 ============ */
  ;({ ctx, state, fns } = boot())
  posts = []
  let resolveLate = null
  postImpl = () =>
    new Promise((resolve) => {
      resolveLate = resolve
    })
  ctx.setData({ inputValue: '在海边拍的' })
  const pending = ctx.send()
  await new Promise((r) => setTimeout(r, 0))
  const turnsBefore = ctx.data.turns.length
  // 用户发了就退出页面：此时请求还在途
  ctx._destroyed = true
  resolveLate({ turn_id: 'late', result: { status: 'matched', items: ITEMS } })
  await pending
  chk('12.1 卸载后晚到的结果不再写回（避免 setData 打到已销毁页面）', ctx.data.turns.length, turnsBefore)
  chk('12.2 卸载后不复位 sending（页面已经没了，setData 是纯浪费）', ctx.data.turns[turnsBefore - 1].pending, true)

  exit()
})()
