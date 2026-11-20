/**
 * privacy 模块断言（隐私授权闸门）
 *
 * 这条链路错了，用户的表现是「点了选图没反应」——最难归因的一类故障。
 * 四个容易写错的分支：
 *   1. 并发时弹两个窗（inflight 没共享）；
 *   2. 找到的是**后台页**的弹窗实例，用户看不见，resolve 永远等不到；
 *   3. 没有可见弹窗时错误地 resolve 拒绝，把微信官方兜底关掉；
 *   4. resolve 被调用两次（同意/拒绝各只能一次）。
 *
 * 每个用例都重新加载模块：privacy 的 `SUPPORTED` 是加载时求值的常量，
 * 共用实例就测不了「老基础库」那条分支。
 *
 * 跑法：node test/test-privacy.js
 */
const path = require('path')
const { makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const ROOT = path.join(__dirname, '..')
const MODULE = ROOT + '/utils/privacy'
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 桩 */

let log = null
let settings = null

/** 造一个 wx，支持关掉某个能力来模拟老基础库 */
function makeWx(opts = {}) {
  const wx = {
    getPrivacySetting: (o) => {
      log.settings++
      if (settings === null) {
        if (o.fail) o.fail({ errMsg: 'getPrivacySetting:fail' })
        return
      }
      o.success(settings)
    },
    requirePrivacyAuthorize: (o) => {
      log.authorize++
      if (opts.deny) o.fail({ errMsg: 'privacy:fail auth deny' })
      else o.success({})
    },
    onNeedPrivacyAuthorization: (cb) => {
      log.listeners++
      log.needAuthCb = cb
    },
    openPrivacyContract: (o) => {
      log.contract++
      if (opts.contractFail && o.fail) o.fail({ errMsg: 'openPrivacyContract:fail' })
    },
    showToast: (o) => log.toasts.push(o.title)
  }
  if (opts.noSupport) delete wx.requirePrivacyAuthorize
  return wx
}

/** 每次调用得到全新的模块实例 */
function load(opts = {}) {
  log = { settings: 0, authorize: 0, listeners: 0, contract: 0, toasts: [], needAuthCb: null }
  settings = opts.settings === undefined ? { needAuthorization: true, privacyContractName: '《相册隐私保护指引》' } : opts.settings
  globalThis.wx = makeWx(opts)
  globalThis.getCurrentPages = () => [{ route: opts.route || 'pages/upload/upload' }]
  delete require.cache[require.resolve(MODULE)]
  return require(MODULE)
}

/** 假弹窗实例：记录被 open 了几次、曝光了什么名称 */
function sheet(route) {
  return {
    __route: route,
    opened: [],
    open(name) {
      this.opened.push(name)
    }
  }
}

;(async () => {
  /* ============ 1. 能力探测 ============ */
  let p = load()
  chk('1.1 有 requirePrivacyAuthorize 即视为支持', p.SUPPORTED, true)
  p = load({ noSupport: true })
  chk('1.2 老基础库视为不支持', p.SUPPORTED, false)

  /* ============ 2. init ============ */
  p = load()
  p.init()
  chk('2.1 注册了 needAuthorization 监听', log.listeners, 1)
  p.init()
  chk('2.2 重复 init 不重复注册（否则一次请求弹两个窗）', log.listeners, 1)
  chk('2.3 init 顺手对一次平台状态', log.settings, 1)

  p = load({ noSupport: true })
  p.init()
  chk('2.4 不支持时不注册监听', log.listeners, 0)

  /* ============ 3. 闸门：通过 / 拒绝 ============ */
  p = load()
  await p.ensureAuthorized()
  chk('3.1 授权通过就放行', log.authorize, 1)

  p = load({ deny: true })
  const denied = await p.ensureAuthorized().then(() => null, (e) => e)
  chk('3.2 拒绝时 reject（页面据此提示未同意）', !!denied, true)
  chk('3.3 拒绝后与平台状态对一次（避免本地标记长期失真）', log.settings, 1)

  p = load({ noSupport: true })
  await p.ensureAuthorized()
  chk('3.4 老基础库直接放行（此时接口本来不会被拦）', log.authorize, 0)

  /* ============ 4. 并发只弹一次 ============ */
  p = load()
  const a = p.ensureAuthorized()
  const b = p.ensureAuthorized()
  await Promise.all([a, b])
  chk('4.1 并发调用共用同一个请求', log.authorize, 1)

  await p.ensureAuthorized()
  chk('4.2 上一轮结束后可以再来一次（inflight 已清）', log.authorize, 2)

  /* ============ 5. 平台回调 → 拉起弹窗 ============ */
  p = load()
  p.init()
  const s1 = sheet()
  p.registerSheet(s1)
  const resolveCalls = []
  log.needAuthCb((r) => resolveCalls.push(r))
  chk('5.1 打开当前页的弹窗', s1.opened.length, 1)
  chk('5.2 弹窗用后台配置的真实协议名', s1.opened[0], '《相册隐私保护指引》')
  chk('5.3 没点之前不 resolve（调用方该等着）', resolveCalls.length, 0)

  /* ============ 6. 没有可见弹窗 → 交给官方兜底 ============ */
  p = load()
  p.init()
  const resolveCalls2 = []
  log.needAuthCb((r) => resolveCalls2.push(r))
  chk('6.1 找不到弹窗时故意不 resolve（resolve 了官方兜底就不弹了）', resolveCalls2.length, 0)

  // 后台页的实例不算：用户看不见，等它等于永久挂起
  p = load({ route: 'pages/upload/upload' })
  p.init()
  const bg = sheet()
  p.registerSheet(bg) // 注册时的 route 被改写成当前页，先伪造一个
  bg.__route = 'pages/chat/chat'
  const resolveCalls3 = []
  log.needAuthCb((r) => resolveCalls3.push(r))
  chk('6.2 只有后台页的弹窗时同样交给官方', resolveCalls3.length, 0)
  chk('6.3 后台页那个也没被打开', bg.opened.length, 0)

  /* ============ 7. 组件挂载晚于授权请求 ============ */
  p = load()
  p.init()
  const lateResolved = []
  log.needAuthCb((r) => lateResolved.push(r))
  const late = sheet()
  p.registerSheet(late)
  chk('7.1 晚挂载不再补弹（控制权已在官方弹窗手里，抢会弹出两个窗）', late.opened.length, 0)
  chk('7.2 同时也没有替官方去 resolve', lateResolved.length, 0)

  /* ============ 8. 同意 / 拒绝 ============ */
  p = load()
  p.init()
  const s2 = sheet()
  p.registerSheet(s2)
  const got = []
  log.needAuthCb((r) => got.push(r))
  p.resolveAgree()
  chk('8.1 同意回调一次', got.length, 1)
  chk('8.2 事件名与按钮 id 都要带（框架靠 id 确认是哪个按钮）', got[0].event + '|' + got[0].buttonId, 'agree|' + p.AGREE_BTN_ID)
  p.resolveAgree()
  chk('8.3 二次同意不重复回调', got.length, 1)

  p = load()
  p.init()
  p.registerSheet(sheet())
  const got2 = []
  log.needAuthCb((r) => got2.push(r))
  p.resolveDeny()
  chk('8.4 拒绝回调', got2[0].event, 'disagree')
  p.resolveDeny()
  chk('8.5 二次拒绝不重复回调', got2.length, 1)

  p = load()
  p.resolveAgree()
  chk('8.6 没有待定请求时点同意不炸', true, true)

  /* ============ 9. 卸载 ============ */
  p = load()
  p.init()
  const s3 = sheet()
  p.registerSheet(s3)
  p.unregisterSheet(s3)
  const got3 = []
  log.needAuthCb((r) => got3.push(r))
  chk('9.1 卸载后不再被选中（不能往已销毁组件里 open）', s3.opened.length, 0)

  /* ============ 10. 平台状态 ============ */
  p = load({ settings: { needAuthorization: false } })
  chk('10.1 不需要授权时返回 false', await p.refreshSetting(), false)

  p = load({ settings: null })
  chk('10.2 读取失败按「不需要」处理（不阻塞用户）', await p.refreshSetting(), false)

  p = load({ noSupport: true })
  chk('10.3 不支持时不发请求', await p.refreshSetting(), false)

  /* ============ 11. 打开官方协议 ============ */
  p = load()
  p.openContract()
  chk('11.1 走官方页面（不是自己拼 URL）', log.contract, 1)

  p = load({ contractFail: true })
  p.openContract()
  chk('11.2 打不开要提示', log.toasts[0], '隐私指引打开失败')

  p = load()
  delete globalThis.wx.openPrivacyContract
  p = (() => {
    delete require.cache[require.resolve(MODULE)]
    return require(MODULE)
  })()
  p.openContract()
  chk('11.3 老基础库没有该 API 时给升级提示', log.toasts[0], '请升级微信后查看')

  exit()
})()
