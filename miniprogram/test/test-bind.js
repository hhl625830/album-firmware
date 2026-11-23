/**
 * bind 页行为断言
 *
 * 这个页面有两条完全不同的路，各自出问题的方式很固定，都读不出错：
 *
 *   蓝牙路（默认）：扫描 → 连接 → 读 INFO →（无 Wi-Fi 才要密码）→ 写码 → 等确认
 *     · INFO 里的 wifi/paired 决定要不要多问一屏，判错了就是"白问一遍密码"或"卡在正在联网"
 *     · 失败后必须留一条「改用配对码」，否则 Android 扫不到 BLE 的用户直接卡死
 *     · STATUS 的顺序必须能被乱序/重复的帧承受（设备侧是状态机，不是请求-应答）
 *
 *   配对码路（降级）：出码 → 倒计时 + 3s 轮询
 *     · 定时器没清（后台还在打接口）、过期还在轮询、网络抖一下就把用户打成失败
 *
 * 跑法：node test/test-bind.js
 */
const path = require('path')
const { loadPage, makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const PAGE = path.join(__dirname, '..', 'pages', 'bind', 'bind.js')
const ROOT = path.join(__dirname, '..')
const { API } = require(ROOT + '/utils/constants')
const realBle = require(ROOT + '/utils/ble')
const { chk, truthy, exit } = makeAsserter()

/* ------------------------------------------------------------------ 定时器接管
 *
 * 页面用真实 setInterval；这里替换成可手动触发的记账版，
 * 否则跑一次 tick 要等 1s，且进程会被定时器挂住不退出。
 * setTimeout 保留原生（测试里用 await sleep(0) 推进微任务），页面里的提示定时器
 * 只会在 scene==='scan' 时写一次数据，不影响断言。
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

/** JSON → ArrayBuffer，模拟从 INFO 特征读回来的字节 */
function bufOf(obj) {
  const s = JSON.stringify(obj)
  const b = new Uint8Array(s.length)
  for (let i = 0; i < s.length; i++) b[i] = s.charCodeAt(i) & 0xff
  return b.buffer
}

/**
 * 假 BLE 会话。记录所有调用顺序，并按 opts 注入失败/数据。
 * 不用真实的 utils/ble.js：那一层由 test-ble.js 单独覆盖，这里只关心
 * 「页面在什么条件下调用了哪个动作」。
 */
let bleCalls = []
let bleStatusCb = null
let bleLostCb = null

function makeBle(opts = {}) {
  bleCalls = []
  bleStatusCb = null
  bleLostCb = null
  const session = {
    async startScan(cb) {
      bleCalls.push('startScan')
      if (opts.scanErr) throw opts.scanErr
      if (opts.found) cb(opts.found)
    },
    async stopScan() {
      bleCalls.push('stopScan')
    },
    async connect(id) {
      bleCalls.push('connect:' + id)
      if (opts.connectErr) throw opts.connectErr
    },
    async discover() {
      bleCalls.push('discover')
      if (opts.discoverErr) throw opts.discoverErr
    },
    async readInfo() {
      bleCalls.push('readInfo')
      if (opts.infoErr) throw opts.infoErr
      return opts.infoBuf || bufOf(opts.info || {})
    },
    async subscribeStatus(cb) {
      bleCalls.push('subscribeStatus')
      bleStatusCb = cb
      return () => bleCalls.push('unsubscribe')
    },
    async writeCredentials(ssid, psk) {
      bleCalls.push('cred:' + ssid + '/' + psk)
      if (opts.credErr) throw opts.credErr
    },
    async writePairCode(code) {
      bleCalls.push('pair:' + code)
      if (opts.pairErr) throw opts.pairErr
    },
    onDisconnect(cb) {
      bleLostCb = cb
    },
    async close() {
      bleCalls.push('close')
    },
    isConnected: () => true,
    currentChunk: () => 61
  }
  // 只替换 createSession，常量用真实模块导出的 —— 页面和测试读同一份 STAGE/CODE
  globalThis.ble = Object.assign({}, realBle, { createSession: () => session })
  return session
}

/* ------------------------------------------------------------------ 装载 */

function boot(bleOpts) {
  const session = makeBle(bleOpts)
  const state = { clipboard: [], toasts: [], switched: [] }
  const page = loadPage(PAGE, {
    consts: ['POLL_INTERVAL', 'POLL_MAX', 'SCAN_HINT_MS'],
    fns: ['pad2', 'rssiText'],
    methods: [
      'onLoad', 'onHide', 'onShow', 'onUnload',
      'startScan', 'onFound', 'stopScan', 'rescan', 'pick', 'decodeUtf8', 'finishIfAlreadyMine',
      'fillCurrentWifi', 'onSsidInput', 'onPskInput', 'togglePsk', 'submitWifi',
      'onStatus', 'doPair', 'awaitBound', 'checkBound', 'onLost', 'fail', 'retry',
      'enterCodeScene', 'useCodeInstead', 'generate', 'regenerate',
      'formatRemain', 'startTimers', 'stopTimers', 'copyCode', 'finish'
    ],
    ctxExtra: {
      _session: null,
      _found: {},
      _scanTimer: null,
      _hintTimer: null,
      _expiresAt: 0,
      _tick: null,
      _poll: null,
      _pollStartedAt: 0,
      _bound: false,
      _unsubStatus: null,
      _leaving: false
    },
    state,
    wxMock: (s) => ({
      setClipboardData: (o) => {
        s.clipboard.push(o.data)
        if (o.success) o.success()
      },
      showToast: (o) => s.toasts.push(o.title),
      switchTab: (o) => s.switched.push(o.url),
      getConnectedWifi: (o) => {
        if (bleOpts && bleOpts.noWifiInfo) o.fail({ errMsg: 'no auth' })
        else o.success({ wifi: { SSID: '家里的WiFi' } })
      }
    })
  })
  const { ctx } = page
  // 页面真实运行时 onLoad 里会 createSession；测试直接调 startScan/pick，得先把会话挂上
  ctx._session = session
  const raw = ctx.setData.bind(ctx)
  // 页面真实运行时 data 与 setData 是同一份状态；沙箱里 setData 只记账，必须合并
  ctx.data = {
    scene: 'scan', devices: [], scanning: false, scanHint: '', target: null,
    ssid: '', psk: '', pskVisible: false, wifiBusy: false,
    stepText: '', stepIndex: 0,
    deviceName: '', errorText: '', errorCanRetry: true,
    digits: [], countdownText: '10:00', expired: false, waitingText: '正在等相框输入…'
  }
  ctx.setData = (patch) => {
    raw(patch)
    ctx.data = Object.assign({}, ctx.data, patch)
  }
  timers = new Map()
  timerSeq = 0
  postCalls = []
  getCalls = []
  return { ctx, state, session, consts: page.consts, fns: page.fns }
}

const CODE_OK = () => ({ code: '123456', expires_in: 600 })
const DEV_FOUND = { deviceId: 'AA:BB', name: '相册-586C', shortName: '586C', rssi: -55 }
const sleep0 = () => new Promise((r) => setTimeout(r, 0))

;(async () => {
  /* ============ 1. 倒计时格式 ============ */
  let { ctx, state, consts, fns } = boot({})
  chk('1.1 满 10 分钟', ctx.formatRemain(600 * 1000), '10:00')
  chk('1.2 61 秒', ctx.formatRemain(61 * 1000), '01:01')
  chk('1.3 59 秒', ctx.formatRemain(59 * 1000), '00:59')
  chk('1.4 归零', ctx.formatRemain(0), '00:00')
  chk('1.5 已过期不出现负数', ctx.formatRemain(-5000), '00:00')
  chk('1.6 不足 1 秒按 1 秒算（不能提前显示 0）', ctx.formatRemain(400), '00:01')

  /* ============ 2. 信号文案 ============ */
  chk('2.1 很近', fns.rssiText(-50), '很近')
  chk('2.2 边界 -60 仍算很近', fns.rssiText(-60), '很近')
  chk('2.3 较近', fns.rssiText(-70), '较近')
  chk('2.4 稍远', fns.rssiText(-80), '稍远')

  /* ============ 3. 扫描与去重 ============ */
  ;({ ctx, state } = boot({}))
  await ctx.startScan()
  chk('3.1 进页面就开扫', bleCalls.indexOf('startScan') >= 0, true)
  chk('3.2 场景是 scan', ctx.data.scene, 'scan')

  ctx.onFound(DEV_FOUND)
  chk('3.3 发现设备进列表', ctx.data.devices.length, 1)
  chk('3.4 名字原样显示（SN 末四位是唯一可辨信息）', ctx.data.devices[0].name, '相册-586C')
  chk('3.5 带信号文案', ctx.data.devices[0].signalText, '很近')

  ctx.onFound(DEV_FOUND)
  chk('3.6 同一台重复上报不重复入列', ctx.data.devices.length, 1)

  ctx.onFound(Object.assign({}, DEV_FOUND, { rssi: -80 }))
  chk('3.7 信号变了要刷新（否则列表一直显示第一次的值）', ctx.data.devices[0].signalText, '稍远')

  ctx.onFound({ deviceId: 'CC:DD', name: '相册-1234', rssi: -30 })
  chk('3.8 多台按信号强到弱（用户先看到最近的那台）', ctx.data.devices[0].name, '相册-1234')

  /* ============ 4. 蓝牙打不开 → 直接给配对码路 ============ */
  ;({ ctx, state } = boot({ scanErr: new Error('蓝牙未开启，请到系统设置里打开蓝牙') }))
  postImpl = async () => CODE_OK()
  await ctx.startScan()
  await sleep0()
  chk('4.1 蓝牙不可用不是错误页，而是换条路', ctx.data.scene, 'code')
  chk('4.2 同时把码取出来（用户不用再点一次）', ctx.data.digits.length, 6)

  /* ============ 5. 有 Wi-Fi 的相框 → 跳过选网 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1C2904D0586C', paired: 0, wifi: 1 } }))
  postImpl = async () => CODE_OK()
  getImpl = async () => ({ devices: [] })
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  // 选中设备后先停扫（不停会一直被回调打断），然后才是 连接 → 查服务 → 读信息
  chk('5.1 连接流程顺序正确', bleCalls.join(','), 'stopScan,connect:AA:BB,discover,readInfo,subscribeStatus,pair:123456')
  chk('5.2 已有 Wi-Fi 就不再问密码', bleCalls.indexOf('cred:家里的WiFi/') < 0, true)
  chk('5.3 直接进配对', ctx.data.scene, 'pairing')
  chk('5.4 配对码从后端取，不由设备生成', postCalls[0].path, API.deviceClaimCode)
  chk('5.5 码写进相框', bleCalls.indexOf('pair:123456') >= 0, true)

  /* ============ 6. 没 Wi-Fi 的相框 → 要密码 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 0, wifi: 0 } }))
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  chk('6.1 没 Wi-Fi 要问', ctx.data.scene, 'wifi')
  // 当前 Wi-Fi 名是"顺手填"，不阻塞进表单：pick 里刻意没 await，这里让微任务跑完再看
  await sleep0()
  chk('6.2 顺手填上手机当前 Wi-Fi 名（用户只需输密码）', ctx.data.ssid, '家里的WiFi')

  // 拿不到当前 Wi-Fi（iOS 未授权定位）也不能拦着用户
  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 0, wifi: 0 }, noWifiInfo: true }))
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  chk('6.3 读不到当前 Wi-Fi 也能手动输', ctx.data.scene, 'wifi')
  chk('6.4 不硬填空字符串', ctx.data.ssid, '')

  /* ============ 7. 密码校验 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 0, wifi: 0 } }))
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  ctx.setData({ ssid: '', psk: '12345678' })
  await ctx.submitWifi()
  chk('7.1 没名字不提交', state.toasts[0], '请填写 Wi-Fi 名称')
  chk('7.2 场景不动（还在表单上，用户补一下就行）', ctx.data.scene, 'wifi')

  ctx.setData({ ssid: '家里的WiFi', psk: '123' })
  await ctx.submitWifi()
  chk('7.3 密码不足 8 位不提交（省一次必然失败的往返）', state.toasts[1], 'Wi-Fi 密码至少 8 位')

  /* ============ 8. 提交 Wi-Fi → STATUS 推进 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 0, wifi: 0 } }))
  postImpl = async () => CODE_OK()
  getImpl = async () => ({ devices: [{ device_id: 'd1', name: '客厅相框', serial_no: 'SN-1' }] })
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  ctx.setData({ ssid: '家里的WiFi', psk: 'password123' })
  await ctx.submitWifi()
  chk('8.1 先订阅通知再写凭据（反了会漏掉第一帧 CRED_OK）', bleCalls.indexOf('subscribeStatus') < bleCalls.indexOf('cred:家里的WiFi/password123'), true)
  chk('8.2 密码原样交给蓝牙层', bleCalls.indexOf('cred:家里的WiFi/password123') >= 0, true)
  postCalls = []

  ctx.onStatus({ stage: realBle.STAGE.CRED_OK, code: 0 })
  chk('8.3 CRED_OK 只推进文案，不提前配对（此时相框还没联网）', ctx.data.stepIndex, 1)
  chk('8.4 还不需要取码', postCalls.length, 0)

  ctx.onStatus({ stage: realBle.STAGE.NET_UP, code: 0 })
  await sleep0()
  chk('8.5 联网后才取配对码', postCalls.length, 1)
  chk('8.6 码写进相框', bleCalls.indexOf('pair:123456') >= 0, true)

  /* ============ 9. 绑定以服务端为准 ============ */
  await ctx.checkBound()
  await sleep0()
  chk('9.1 服务端出现设备 → bound', ctx.data.scene, 'bound')
  chk('9.2 用服务端给的名字', ctx.data.deviceName, '客厅相框')
  chk('9.3 确认后停表', liveCount(), 0)
  chk('9.4 确认后撤掉状态订阅（页面要销毁了，不能留监听）', bleCalls.indexOf('unsubscribe') >= 0, true)

  getCalls = []
  await ctx.checkBound()
  chk('9.5 已确认不再轮询', getCalls.length, 0)

  /* ============ 10. STATUS 报错 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 0, wifi: 0 } }))
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  ctx.setData({ ssid: '家里的WiFi', psk: 'password123' })
  postImpl = async () => CODE_OK()
  await ctx.submitWifi()

  ctx.onStatus({ stage: realBle.STAGE.IDLE, code: realBle.CODE.BAD_CRED })
  chk('10.1 凭据没收到就退回表单（别让用户从头再连一次）', ctx.data.scene, 'wifi')
  chk('10.2 给出可理解的提示', state.toasts[state.toasts.length - 1], 'Wi-Fi 信息没收到，请再试一次')

  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 0, wifi: 1 } }))
  ctx.onFound(DEV_FOUND)
  postImpl = async () => CODE_OK()
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  ctx.onStatus({ stage: realBle.STAGE.IDLE, code: realBle.CODE.CLAIM_FAILED })
  chk('10.3 码被拒 → 失败页', ctx.data.scene, 'error')
  chk('10.4 可以重试', ctx.data.errorCanRetry, true)

  /* ============ 11. 已绑定的相框 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 1, wifi: 1 } }))
  getImpl = async () => ({ devices: [{ device_id: 'd1', name: '客厅相框', serial_no: 'SN-1' }] })
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  chk('11.1 是本账号的 → 直接成功，不重复写码', ctx.data.scene, 'bound')
  chk('11.2 没写过配对码', bleCalls.indexOf('pair:123456') >= 0, false)

  ;({ ctx, state } = boot({ info: { sn: 'SN-OTHER', paired: 1, wifi: 1 } }))
  getImpl = async () => ({ devices: [{ device_id: 'd1', name: '客厅相框', serial_no: 'SN-1' }] })
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  chk('11.3 别人的相框 → 不能绑，告诉用户去哪解绑', ctx.data.scene, 'error')
  chk('11.4 文案要给出路', ctx.data.errorText.indexOf('解除绑定') >= 0, true)
  chk('11.5 不给重试（重试还是同一台，白费力气）', ctx.data.errorCanRetry, false)

  /* ============ 12. 连接失败与断开 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1' }, connectErr: new Error('连接失败，请靠近相框再试') }))
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  chk('12.1 连接失败进失败页', ctx.data.scene, 'error')
  chk('12.2 原样透出原因（用户要知道是"靠近"不是"重装"）', ctx.data.errorText, '连接失败，请靠近相框再试')

  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 0, wifi: 1 } }))
  ctx.onFound(DEV_FOUND)
  postImpl = async () => CODE_OK()
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  bleLostCb({ deviceId: 'AA:BB' })
  chk('12.3 中途断开要说清楚', ctx.data.scene, 'error')
  chk('12.4 断开后停表', liveCount(), 0)

  // 已经成功之后再断开（用户走远了）不该把成功页打回失败
  ;({ ctx, state } = boot({ info: { sn: 'SN-1', paired: 1, wifi: 1 } }))
  getImpl = async () => ({ devices: [{ device_id: 'd1', name: '客厅相框', serial_no: 'SN-1' }] })
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  bleLostCb({ deviceId: 'AA:BB' })
  chk('12.5 成功页不被断开事件打回失败', ctx.data.scene, 'bound')

  /* ============ 13. 降级入口 ============ */
  ;({ ctx, state } = boot({ info: { sn: 'SN-1' }, connectErr: new Error('boom') }))
  postImpl = async () => CODE_OK()
  await ctx.startScan()
  ctx.onFound(DEV_FOUND)
  await ctx.pick({ currentTarget: { dataset: { id: 'AA:BB' } } })
  await ctx.useCodeInstead()
  await sleep0()
  chk('13.1 失败后能改用配对码', ctx.data.scene, 'code')
  chk('13.2 走配对码前先关掉蓝牙会话', bleCalls.indexOf('close') >= 0, true)
  chk('13.3 码要取出来', ctx.data.digits.length, 6)

  /* ============ 14. 配对码路：出码与错误分类 ============ */
  ;({ ctx, state } = boot({}))
  postImpl = async () => CODE_OK()
  await ctx.enterCodeScene('')
  chk('14.1 进配对码场景', ctx.data.scene, 'code')
  chk('14.2 拆成 6 位且带稳定下标', ctx.data.digits.map((d) => d.i).join(','), '0,1,2,3,4,5')
  chk('14.3 顺序正确', ctx.data.digits.map((d) => d.c).join(''), '123456')
  chk('14.4 倒计时从 10:00 起', ctx.data.countdownText, '10:00')

  postImpl = async () => ({ code: '12345', expires_in: 600 })
  ;({ ctx, state } = boot({}))
  await ctx.enterCodeScene('')
  await sleep0()
  chk('14.5 不是 6 位就不渲染', ctx.data.scene, 'error')

  postImpl = async () => {
    throw Object.assign(new Error('exhausted'), { code: 'CLAIM_CODE_EXHAUSTED' })
  }
  ;({ ctx, state } = boot({}))
  await ctx.enterCodeScene('')
  await sleep0()
  chk('14.6 码池耗尽与网络失败文案分开', ctx.data.errorText, '系统繁忙，请稍后重试')

  /* ============ 15. 过期时间口径 ============ */
  ;({ ctx, state } = boot({}))
  postImpl = async () => ({ code: '123456', expires_in: 600, expires_at: new Date(Date.now() - 30000).toISOString() })
  await ctx.enterCodeScene('')
  chk('15.1 有绝对时间时不信 expires_in', ctx.data.countdownText, '00:00')

  ;({ ctx, state } = boot({}))
  postImpl = async () => ({ code: '123456', expires_at: new Date(Date.now() + 300000).toISOString() })
  await ctx.enterCodeScene('')
  chk('15.2 用服务端给的剩余时间', ctx.data.countdownText, '05:00')

  /* ============ 16. 定时器生命周期 ============ */
  ;({ ctx, state } = boot({}))
  postImpl = async () => CODE_OK()
  await ctx.enterCodeScene('')
  chk('16.1 出码后起两个定时器（倒计时 + 轮询）', liveCount(), 2)
  ctx.onHide()
  chk('16.2 页面藏起来要停表', liveCount(), 0)
  ctx.onShow()
  chk('16.3 回来时码没过期 → 继续等', liveCount(), 2)
  ctx.onUnload()
  chk('16.4 页面销毁一律停表', liveCount(), 0)

  /* ============ 17. 倒计时走到 0 ============ */
  ;({ ctx, state } = boot({}))
  postImpl = async () => CODE_OK()
  await ctx.enterCodeScene('')
  ctx._expiresAt = Date.now() - 1000
  fireByMs(1000)
  chk('17.1 标记过期', ctx.data.expired, true)
  chk('17.2 倒计时停在 00:00', ctx.data.countdownText, '00:00')
  chk('17.3 清掉等待文案', ctx.data.waitingText, '')
  chk('17.4 过期后停表（不自动重生成）', liveCount(), 0)

  /* ============ 18. 复制与跳转 ============ */
  ;({ ctx, state } = boot({}))
  postImpl = async () => CODE_OK()
  await ctx.enterCodeScene('')
  ctx.copyCode()
  chk('18.1 复制整串码', state.clipboard[0], '123456')
  chk('18.2 给出反馈', state.toasts[0], '已复制')
  ctx.setData({ expired: true })
  ctx.copyCode()
  chk('18.3 过期就不复制', state.clipboard.length, 1)

  ctx.finish()
  chk('18.4 连完去传图', state.switched[0], '/pages/upload/upload')

  exit()
})()
