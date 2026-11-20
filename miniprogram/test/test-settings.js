/**
 * settings 页行为断言
 *
 * 只测"不值得读的复杂度"：解绑这条写操作的四个分支（取消 / 成功 / 404 / 连点），
 * 以及加载失败的降级。setData 有没有被调用一律不断言。
 *
 * 跑法：node test/test-settings.js
 */
const { loadPage, makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const PAGE = require('path').join(__dirname, '..', 'pages', 'settings', 'settings.js')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 依赖注入
 *
 * harness 只抽取页面**自身**的函数，require 进来的东西不在沙箱里。
 * new Function 的作用域链走到 global，所以从这里补：
 *   API / get / post / formatBytes / privacy
 * 模块路径用真实实现，避免测试里手抄一份常量（假保险）。
 */
const ROOT = require('path').join(__dirname, '..')
const { API } = require(ROOT + '/utils/constants')
const format = require(ROOT + '/utils/format')

let posted = []
let getImpl = null
let contractCalls = 0

globalThis.API = API
globalThis.formatBytes = format.formatBytes
globalThis.get = async () => getImpl()
globalThis.post = async (path, body) => {
  posted.push({ path, body })
  if (postImpl) return postImpl(path, body)
  return {}
}
let postImpl = null
globalThis.privacy = { openContract: () => { contractCalls++ } }

/* ------------------------------------------------------------------ 装载 */

const HOUSEHOLD = {
  name: '我的家',
  devices: [{ device_id: 'dev_1', name: '客厅相框', online: true, fw: 'v1.0.0', cache: { count: 12, bytes: 8 * 1024 * 1024 } }]
}

function boot(opts = {}) {
  const state = { toasts: [], relaunched: [], navigated: [], modal: null, loading: 0 }
  const page = loadPage(PAGE, {
    fns: ['versionText'],
    methods: ['onLoad', 'load', 'onUnbind', 'doUnbind', 'openPrivacy', 'goBind'],
    ctxExtra: { _unbinding: false },
    state,
    wxMock: (s) => ({
      showModal: (o) => {
        s.modal = o
        // 默认"用户点了确认"，用例可覆盖
        if (opts.modalConfirm !== false) o.success({ confirm: true })
        else o.success({ confirm: false, cancel: true })
      },
      showLoading: () => { s.loading++ },
      hideLoading: () => { s.loading-- },
      showToast: (o) => s.toasts.push(o.title),
      reLaunch: (o) => s.relaunched.push(o.url),
      navigateTo: (o) => s.navigated.push(o.url),
      getAccountInfoSync: () => ({
        miniProgram: { envVersion: opts.envVersion || 'develop', version: opts.version || '1.2.3' }
      })
    })
  })
  const { ctx, fns } = page
  // harness 的 setData 只记账不合并，这里按真实语义合一次，后续方法才能读到 this.data
  const setData = ctx.setData.bind(ctx)
  ctx.setData = (patch) => {
    setData(patch)
    ctx.data = Object.assign({}, ctx.data, patch)
  }
  return { ctx, state, fns }
}

;(async () => {
  /* ============ 1. 加载：正常 / 无设备 / 失败 ============ */

  getImpl = async () => HOUSEHOLD
  let { ctx, state } = boot()
  await ctx.load()
  chk('1.1 拿到设备后进 ready', ctx.data.scene, 'ready')
  chk('1.2 设备名', ctx.data.deviceName, '客厅相框')
  chk('1.3 在线', ctx.data.online, true)
  chk('1.4 缓存文案含张数与体积', ctx.data.cacheText, '12 张 · 8.0 MB')

  getImpl = async () => ({ devices: [] })
  ;({ ctx, state } = boot())
  await ctx.load()
  chk('1.5 没有设备 → unbound', ctx.data.scene, 'unbound')
  chk('1.6 顺手清掉 deviceId，避免解绑打到不存在的设备', ctx.data.deviceId, '')

  getImpl = async () => { throw Object.assign(new Error('boom'), { statusCode: 500 }) }
  ;({ ctx, state } = boot())
  await ctx.load()
  chk('1.7 接口失败 → error（不是空页面）', ctx.data.scene, 'error')

  /* ============ 2. 解绑：二次确认是硬要求 ============ */

  posted = []
  getImpl = async () => HOUSEHOLD
  ;({ ctx, state } = boot({ modalConfirm: false }))
  await ctx.load()
  ctx.onUnbind()
  chk('2.1 点解绑先弹确认框', !!state.modal, true)
  chk('2.2 取消时一个请求都不发', posted.length, 0)
  chk('2.3 取消时不跳转', state.relaunched.length, 0)

  /* ============ 3. 解绑成功 ============ */

  posted = []
  ;({ ctx, state } = boot())
  await ctx.load()
  ctx.onUnbind()
  await new Promise((r) => setTimeout(r, 0)) // 等 doUnbind 的 await post 走完
  chk('3.1 请求打到 unbind', posted.length && posted[0].path, '/v1/devices/dev_1/unbind')
  chk('3.2 loading 收干净（不留遮罩）', state.loading, 0)
  chk('3.3 提示已解除', state.toasts[0], '已解除绑定')
  // 跳转刻意延后 600ms：先让 toast 落一下，否则页面一切走用户根本没看见「已解除」
  chk('3.4 不立刻跳（留给 toast 的时间）', state.relaunched.length, 0)

  await new Promise((r) => setTimeout(r, 700))
  chk('3.5 用 reLaunch 而不是 navigateBack（首页 onShow 有 30s 节流）', state.relaunched[0], '/pages/home/home')
  chk('3.6 只跳一次', state.relaunched.length, 1)

  /* ============ 4. 连点：只发一次 ============ */

  posted = []
  ;({ ctx, state } = boot())
  await ctx.load()
  ctx.doUnbind()
  ctx.doUnbind() // 第二次必须被 _unbinding 挡掉
  await new Promise((r) => setTimeout(r, 0))
  chk('4.1 连点只发一次请求', posted.length, 1)

  /* ============ 5. 404：设备已经不在了 ============ */

  posted = []
  postImpl = async () => { throw Object.assign(new Error('gone'), { statusCode: 404 }) }
  let loadCount = 0
  getImpl = async () => { loadCount++; return HOUSEHOLD }
  ;({ ctx, state } = boot())
  await ctx.load()
  loadCount = 0
  await ctx.doUnbind()
  chk('5.1 404 文案与网络失败区分开', state.toasts[0], '这台相框已经不在了')
  chk('5.2 404 后重拉一次让页面与云端对齐', loadCount, 1)
  chk('5.3 失败后不跳转（留在原页）', state.relaunched.length, 0)
  chk('5.4 失败要复位锁，否则重试按钮永久失效', ctx._unbinding, false)
  postImpl = null

  /* ============ 6. 隐私指引 ============ */

  contractCalls = 0
  ;({ ctx, state } = boot())
  ctx.openPrivacy()
  chk('6.1 打开隐私指引走 privacy.openContract（不是自己拼 URL）', contractCalls, 1)

  ;({ ctx, state } = boot())
  ctx.goBind()
  chk('6.2 未连接时去配对页', state.navigated[0], '/pages/bind/bind')

  /* ============ 7. 版本文案 ============ */

  let r = boot({ envVersion: 'release', version: '2.4.1' })
  chk('7.1 正式版显示版本号', r.fns.versionText(), '2.4.1')
  r = boot({ envVersion: 'trial' })
  chk('7.2 体验版没有版本号，显示环境名', r.fns.versionText(), '体验版')
  r = boot({ envVersion: 'develop' })
  chk('7.3 开发版同理', r.fns.versionText(), '开发版')

  exit()
})()
