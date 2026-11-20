/**
 * privacy.js — 隐私授权统一收口
 *
 * 背景：《微信小程序隐私保护指引》要求，调用选图等隐私接口前必须先取得用户同意。
 * 未同意时接口不是「警告」而是**直接失败**，因此这里做统一闸门，页面不得裸调隐私接口。
 *
 * 三条铁律：
 *   1. 任何隐私接口（chooseMedia / chooseImage / getLocation …）调用前必须先 await ensureAuthorized()
 *   2. onNeedPrivacyAuthorization 交来的 resolve 必须被调用：同意/拒绝各只能调一次（可先调一次
 *      event=exposureAuthorization 做曝光告知）。只在隐藏弹窗而不调 resolve，调用方会一直挂起，
 *      用户看到的就是「点了没反应」，比不做自定义弹窗更糟
 *   3. 基础库不支持时直接放行（老版本没有隐私框架，此时调用接口本来就不会被拦）
 *
 * 官方兜底：若平台触发 onNeedPrivacyAuthorization 后开发者未响应，微信会自己弹官方弹窗。
 * 因此「不响应」比「响应了但卡住」更安全 —— 找不到可见弹窗时故意不 resolve，把控制权交回微信。
 *
 * 平台能力依赖（最低基础库 2.32.3）：
 *   wx.getPrivacySetting / wx.requirePrivacyAuthorize / wx.onNeedPrivacyAuthorization / wx.openPrivacyContract
 */

const AGREE_BTN_ID = 'privacy-agree-btn'

/** 是否具备隐私框架能力；老基础库下为 false，此时一律放行 */
const SUPPORTED = typeof wx !== 'undefined' && typeof wx.requirePrivacyAuthorize === 'function'

const state = {
  /** 平台判定「仍需授权」；仅用于界面展示，不作为放行依据（可能被用户在其他入口改掉） */
  needAuthorization: false,
  /** 隐私协议名称，由 getPrivacySetting 返回，形如《xxx隐私保护指引》 */
  contractName: '《用户隐私保护指引》',
  /** onNeedPrivacyAuthorization 交过来的 resolve，等待用户点击后回调 */
  pendingResolve: null,
  /** 并发闸门：多处同时要授权时共用一个 Promise，避免弹出两个弹窗 */
  inflight: null
}

/** 已挂载的弹窗组件实例；tabBar 页面常驻，因此按页面路由索引，取当前页那个 */
const sheets = []

function currentRoute() {
  const pages = typeof getCurrentPages === 'function' ? getCurrentPages() : []
  return pages.length ? pages[pages.length - 1].route : ''
}

/**
 * 组件挂载后登记自己。
 *
 * 这里**刻意不做「晚挂载补弹」**：`handleNeedAuth` 在找不到弹窗时已经选择不 resolve、
 * 把控制权交给微信官方弹窗；此刻再弹一个自定义窗，会和官方弹窗抢同一次同意，
 * 用户点掉一个另一个还挂着，`pendingResolve` 也会悬空。
 * 早先这里留着 `if (state.pendingResolve) inst.open(...)`，而 `pendingResolve` 只在
 * 找到弹窗时才赋值 —— 那是个永远进不去的分支，删掉比留着注释更不容易误读。
 */
function registerSheet(inst) {
  inst.__route = currentRoute()
  if (sheets.indexOf(inst) === -1) sheets.push(inst)
}

function unregisterSheet(inst) {
  const i = sheets.indexOf(inst)
  if (i !== -1) sheets.splice(i, 1)
}

/**
 * 只取「当前页」挂载的那个弹窗。
 * tabBar 页面常驻，多个实例同时存在；若取到后台页面的实例，弹窗用户看不见，
 * resolve 会永远等不到点击 —— 这种情况按无弹窗处理，让官方兜底弹窗接手。
 */
function pickSheet() {
  const route = currentRoute()
  if (!route) return null
  for (let i = sheets.length - 1; i >= 0; i--) {
    if (sheets[i].__route === route) return sheets[i]
  }
  return null
}

/** 读取当前授权状态。返回 Promise<boolean>，true 表示仍需授权 */
function refreshSetting() {
  return new Promise((resolve) => {
    if (!SUPPORTED || typeof wx.getPrivacySetting !== 'function') {
      resolve(false)
      return
    }
    wx.getPrivacySetting({
      success: (res) => {
        state.needAuthorization = !!res.needAuthorization
        if (res.privacyContractName) state.contractName = res.privacyContractName
        resolve(state.needAuthorization)
      },
      fail: () => resolve(false)
    })
  })
}

/**
 * 弹窗内部被点击「同意」时调用。
 * buttonId 必须与弹窗内 button 的 id 一致，框架靠它确认是哪个按钮完成了授权。
 * 注意基础库 3.0.1 / 2.32.3 有已知问题：button 不带 id 时点击不回触发回调，因此 wxml 中 id 是必需的。
 */
function resolveAgree() {
  const resolve = state.pendingResolve
  state.pendingResolve = null
  state.needAuthorization = false
  if (resolve) resolve({ event: 'agree', buttonId: AGREE_BTN_ID })
}

/** 弹窗内被点击「暂不同意」或点遮罩时调用 */
function resolveDeny() {
  const resolve = state.pendingResolve
  state.pendingResolve = null
  if (resolve) resolve({ event: 'disagree' })
}

/** 平台在隐私接口被调用且未授权时回调，这里负责把弹窗拉起来 */
function handleNeedAuth(resolve) {
  const sheet = pickSheet()

  if (!sheet) {
    /*
     * 没有可见的弹窗（组件未挂载，或当前页不是挂载页）。
     * 此时**故意不调用 resolve**：不响应会让微信自己弹官方隐私弹窗接手，
     * 用户仍能完成授权、接口仍能继续。若这里改成 resolve 拒绝，官方弹窗就不会出现，
     * 用户只会收到一个「未授权」报错，等于把可用的兜底关掉了。
     */
    console.warn('[privacy] 当前页无隐私弹窗组件，交由微信官方弹窗处理')
    return
  }

  state.pendingResolve = resolve
  state.needAuthorization = true
  sheet.open(state.contractName)
}

/**
 * 授权闸门。所有隐私接口调用前必须先过这一关。
 * resolve = 已同意或无需同意；reject = 用户拒绝。
 */
function ensureAuthorized() {
  if (!SUPPORTED) return Promise.resolve()
  if (state.inflight) return state.inflight

  const p = new Promise((resolve, reject) => {
    wx.requirePrivacyAuthorize({
      success: () => {
        state.needAuthorization = false
        resolve()
      },
      fail: (err) => {
        // 用户拒绝后与平台状态对一次，避免本地标记长期失真
        refreshSetting()
        reject(err || { errMsg: 'privacy: denied' })
      }
    })
  })

  state.inflight = p
  p.then(
    () => {
      state.inflight = null
    },
    () => {
      state.inflight = null
    }
  )
  return p
}

/** 打开官方隐私协议页（用户点协议名时） */
function openContract() {
  if (typeof wx.openPrivacyContract !== 'function') {
    wx.showToast({ title: '请升级微信后查看', icon: 'none' })
    return
  }
  wx.openPrivacyContract({
    fail: () => wx.showToast({ title: '隐私指引打开失败', icon: 'none' })
  })
}

/** app.js onLaunch 调用一次即可；重复调用只注册一次监听 */
let inited = false

function init() {
  if (inited) return
  inited = true
  if (!SUPPORTED) {
    console.warn('[privacy] 基础库不支持隐私框架，已跳过授权闸门')
    return
  }
  if (typeof wx.onNeedPrivacyAuthorization === 'function') {
    wx.onNeedPrivacyAuthorization((resolve) => handleNeedAuth(resolve))
  }
  refreshSetting()
}

module.exports = {
  AGREE_BTN_ID,
  SUPPORTED,
  init,
  ensureAuthorized,
  refreshSetting,
  openContract,
  registerSheet,
  unregisterSheet,
  resolveAgree,
  resolveDeny
}
