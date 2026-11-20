/**
 * bind 页行为断言
 *
 * 配对页是「等一个不会通知你的事件」的页面：倒计时 + 3s 轮询。
 * 这类页面出问题的方式很固定 —— 定时器没清（后台还在打接口）、
 * 过期了还在轮询、一次性事件被重复处理、网络抖一下就把用户打成失败。
 * 这四种都读不出错，必须断言。
 *
 * 跑法：node test/test-bind.js
 */
const path = require('path')
const { loadPage, makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const PAGE = path.join(__dirname, '..', 'pages', 'bind', 'bind.js')
const ROOT = path.join(__dirname, '..')
const { API } = require(ROOT + '/utils/constants')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 定时器接管
 *
 * 页面用真实 setInterval；这里替换成可手动触发的记账版，
 * 否则跑一次 tick 要等 1s，且进程会被定时器挂住不退出。
 */
let timers = new Map()
let timerSeq = 0
globalThis.setInterval = (fn, ms) => {
  const id = ++timerSeq
  timers.set(id, { fn, ms })
  return id
}
globalThis.clearInterval = (id) => {
  timers.delete(id)
}

/** 按间隔找出 tick（1s）与 poll（POLL_INTERVAL） */
function fireByMs(ms) {
  const hit = [...timers.values()].find((t) => t.ms === ms)
  if (!hit) throw new Error('没有间隔为 ' + ms + 'ms 的定时器')
  return hit.fn()
}
function liveCount() {
  return timers.size
}

/* ------------------------------------------------------------------ 依赖注入 */

let postImpl = null
let getImpl = null
let postCalls = []
let getCalls = []

globalThis.API = API
globalThis.post = async (p, body) => {
  postCalls.push({ path: p, body })
  return postImpl(p, body)
}
globalThis.get = async (p) => {
  getCalls.push({ path: p })
  return getImpl(p)
}

/* ------------------------------------------------------------------ 装载 */

function boot() {
  const state = { clipboard: [], toasts: [], switched: [] }
  const page = loadPage(PAGE, {
    consts: ['POLL_INTERVAL', 'POLL_MAX'],
    fns: ['pad2'],
    methods: [
      'onLoad', 'onHide', 'onShow', 'onUnload',
      'generate', 'regenerate', 'formatRemain', 'startTimers', 'stopTimers',
      'checkBound', 'copyCode', 'finish'
    ],
    ctxExtra: { _expiresAt: 0, _tick: null, _poll: null, _pollStartedAt: 0, _bound: false, _requesting: false },
    state,
    wxMock: (s) => ({
      setClipboardData: (o) => {
        s.clipboard.push(o.data)
        if (o.success) o.success()
      },
      showToast: (o) => s.toasts.push(o.title),
      switchTab: (o) => s.switched.push(o.url)
    })
  })
  const { ctx } = page
  const raw = ctx.setData.bind(ctx)
  ctx.data = { scene: 'loading', digits: [], countdownText: '10:00', expired: false, waitingText: '正在等相框输入…', deviceName: '', errorText: '' }
  ctx.setData = (patch) => {
    raw(patch)
    ctx.data = Object.assign({}, ctx.data, patch)
  }
  timers = new Map()
  timerSeq = 0
  return { ctx, state, consts: page.consts, fns: page.fns }
}

const CODE_OK = () => ({ code: '123456', expires_in: 600 })

;(async () => {
  /* ============ 1. 倒计时格式 ============ */
  let { ctx, state, consts, fns } = boot()
  chk('1.1 满 10 分钟', ctx.formatRemain(600 * 1000), '10:00')
  chk('1.2 61 秒', ctx.formatRemain(61 * 1000), '01:01')
  chk('1.3 59 秒', ctx.formatRemain(59 * 1000), '00:59')
  chk('1.4 归零', ctx.formatRemain(0), '00:00')
  chk('1.5 已过期不出现负数', ctx.formatRemain(-5000), '00:00')
  chk('1.6 不足 1 秒按 1 秒算（不能提前显示 0）', ctx.formatRemain(400), '00:01')

  /* ============ 2. 出码成功 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  await ctx.generate()
  chk('2.1 进就绪态', ctx.data.scene, 'ready')
  chk('2.2 拆成 6 位', ctx.data.digits.length, 6)
  chk('2.3 每一位带稳定下标（wx:key 需要）', ctx.data.digits.map((d) => d.i).join(','), '0,1,2,3,4,5')
  chk('2.4 顺序正确', ctx.data.digits.map((d) => d.c).join(''), '123456')
  chk('2.5 倒计时从 10:00 起', ctx.data.countdownText, '10:00')

  /* ============ 3. 码格式异常 ============ */
  postImpl = async () => ({ code: '12345', expires_in: 600 })
  ;({ ctx, state, consts, fns } = boot())
  await ctx.generate()
  chk('3.1 不是 6 位就不渲染（当失败处理）', ctx.data.scene, 'error')
  chk('3.2 错误文案', ctx.data.errorText, '网络或服务异常，请稍后重试')

  postImpl = async () => ({ code: 'abcdef', expires_in: 600 })
  ;({ ctx, state, consts, fns } = boot())
  await ctx.generate()
  chk('3.3 非数字同样拒绝', ctx.data.scene, 'error')

  /* ============ 4. 错误分类 ============ */
  postImpl = async () => {
    throw Object.assign(new Error('exhausted'), { code: 'CLAIM_CODE_EXHAUSTED' })
  }
  ;({ ctx, state, consts, fns } = boot())
  await ctx.generate()
  chk('4.1 码池耗尽与网络失败文案分开（用户该做的事不同）', ctx.data.errorText, '系统繁忙，请稍后重试')

  postImpl = async () => {
    throw Object.assign(new Error('net'), { code: 'NETWORK' })
  }
  ;({ ctx, state, consts, fns } = boot())
  await ctx.generate()
  chk('4.2 其他错误统一文案', ctx.data.errorText, '网络或服务异常，请稍后重试')

  /* ============ 5. 过期时间口径 ============ */
  ;({ ctx, state, consts, fns } = boot())
  // 服务端说已经过期，但 expires_in 还写着 600：必须以绝对时间为准
  postImpl = async () => ({ code: '123456', expires_in: 600, expires_at: new Date(Date.now() - 30000).toISOString() })
  await ctx.generate()
  chk('5.1 有绝对时间时不信 expires_in（本机时钟被改也不会错得太离谱）', ctx.data.countdownText, '00:00')

  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => ({ code: '123456', expires_at: new Date(Date.now() + 300000).toISOString() })
  await ctx.generate()
  chk('5.2 用服务端给的剩余时间', ctx.data.countdownText, '05:00')

  /* ============ 6. 定时器生命周期 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  await ctx.generate()
  chk('6.1 出码后起两个定时器（倒计时 + 轮询）', liveCount(), 2)

  ctx.onHide()
  chk('6.2 页面藏起来要停表（后台还打接口是纯浪费）', liveCount(), 0)

  ctx.onShow()
  chk('6.3 回来时码还没过期 → 继续等', liveCount(), 2)

  ctx.onUnload()
  chk('6.4 页面销毁一律停表', liveCount(), 0)

  /* ============ 7. 倒计时走到 0 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  await ctx.generate()
  ctx._expiresAt = Date.now() - 1000 // 让下一拍就过期
  fireByMs(1000)
  chk('7.1 标记过期', ctx.data.expired, true)
  chk('7.2 倒计时停在 00:00', ctx.data.countdownText, '00:00')
  chk('7.3 清掉等待文案（不该再显示「正在等相框输入」）', ctx.data.waitingText, '')
  chk('7.4 过期后停掉两个定时器（不自动重生成：屏幕上的数字自己跳很吓人）', liveCount(), 0)

  // 没过期时 tick 只更新数字
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  await ctx.generate()
  fireByMs(1000)
  chk('7.5 未过期不置 expired', ctx.data.expired, false)
  chk('7.6 数字仍在走', /^09:5\d$/.test(ctx.data.countdownText) || ctx.data.countdownText === '10:00', true)

  /* ============ 8. 确认绑定 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  getImpl = async () => ({ devices: [{ device_id: 'dev_1', name: '客厅相框' }] })
  await ctx.generate()
  await ctx.checkBound()
  chk('8.1 轮询到设备 → bound', ctx.data.scene, 'bound')
  chk('8.2 带上设备名（恭喜话术要有名字才对得上）', ctx.data.deviceName, '客厅相框')
  chk('8.3 确认后立刻停表（多打一次可能读到刚解绑的中间态）', liveCount(), 0)

  getCalls = []
  await ctx.checkBound()
  chk('8.4 已确认后不再轮询', getCalls.length, 0)

  /* ============ 9. 轮询的容错 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  getImpl = async () => ({ devices: [] })
  await ctx.generate()
  await ctx.checkBound()
  chk('9.1 还没输入完 → 保持就绪态（不能闪回 loading）', ctx.data.scene, 'ready')
  chk('9.2 继续等', liveCount(), 2)

  getImpl = async () => {
    throw Object.assign(new Error('net'), { code: 'NETWORK' })
  }
  await ctx.checkBound()
  chk('9.3 网络抖一下不能把用户从「等着」打成「失败」', ctx.data.scene, 'ready')

  /* ============ 10. 轮询上限 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  getCalls = []
  getImpl = async () => ({ devices: [] })
  await ctx.generate()
  ctx._pollStartedAt = Date.now() - (consts.POLL_MAX + 1000)
  await ctx.checkBound()
  chk('10.1 超过上限不再请求', getCalls.length, 0)
  chk('10.2 同时停表（码 TTL 早过了，继续打没意义）', liveCount(), 0)

  /* ============ 11. 复制 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postImpl = async () => CODE_OK()
  await ctx.generate()
  ctx.copyCode()
  chk('11.1 复制整串码', state.clipboard[0], '123456')
  chk('11.2 给出反馈', state.toasts[0], '已复制')

  ctx.setData({ expired: true })
  ctx.copyCode()
  chk('11.3 过期就不复制（贴出去也是个废码）', state.clipboard.length, 1)

  /* ============ 12. 重新生成 ============ */
  ;({ ctx, state, consts, fns } = boot())
  postCalls = []
  postImpl = async () => CODE_OK()
  await ctx.generate()
  ctx.regenerate()
  await new Promise((r) => setTimeout(r, 0))
  chk('12.1 重新生成会再取一次码', postCalls.length, 2)
  chk('12.2 重新生成后仍是两个定时器（旧的必须被替换，不是累加）', liveCount(), 2)

  /* ============ 13. 完成跳转 ============ */
  ;({ ctx, state, consts, fns } = boot())
  ctx.finish()
  chk('13.1 连完去传图（用户下一步就是传第一张）', state.switched[0], '/pages/upload/upload')

  exit()
})()
