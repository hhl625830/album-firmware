/**
 * app.js — 全局入口
 *
 * 职责只有四件：注册隐私授权、静默登录、全局错误兜底、版本更新检查。
 * 业务逻辑一律不放这里。
 */
const auth = require('./utils/auth')
const privacy = require('./utils/privacy')
const { ENV } = require('./utils/constants')

App({
  globalData: {
    /** 会话 token，由 utils/auth 统一维护，此处只读 */
    session: null,
    /** 家庭摘要，GET /v1/households/me 的缓存，页面可读不可写 */
    household: null,
    env: ENV
  },

  onLaunch() {
    // 隐私授权必须最先注册：早于任何隐私接口调用，否则平台会走默认弹窗
    privacy.init()
    this.checkUpdate()
    // 静默登录不阻塞首屏：失败时各页面自己的 request 会再次触发
    auth.ensureSession().catch((err) => {
      console.warn('[app] 静默登录失败，将在首次请求时重试', err)
    })
  },

  /**
   * 小程序热更新：发现新版本后静默下载，下次冷启动生效。
   * 需基础库版本支持 wx.getUpdateManager，不支持时静默跳过。
   */
  checkUpdate() {
    if (!wx.getUpdateManager) return
    const updateManager = wx.getUpdateManager()
    updateManager.onUpdateReady(() => {
      wx.showModal({
        title: '发现新版本',
        content: '重启后生效',
        showCancel: false,
        success: () => updateManager.applyUpdate()
      })
    })
    updateManager.onUpdateFailed(() => {
      console.warn('[app] 新版本下载失败')
    })
  }
})
