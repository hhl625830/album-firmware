/**
 * settings.js — 设置
 *
 * 只有三件事，且都有真实支撑：
 *   设备信息  GET /v1/households/me（与首页同一接口，不新增契约）
 *   解除绑定  POST /v1/devices/{id}/unbind
 *   隐私指引  wx.openPrivacyContract
 *
 * 不做静音 / 缓存策略：设备端 audio 未落地、后端无 set_mute 命令类型，
 * 给了开关也只会变成「点了没反应」。
 */
const { API } = require('../../utils/constants')
const { get, post } = require('../../utils/request')
const { formatBytes } = require('../../utils/format')
const privacy = require('../../utils/privacy')

/** 版本号：开发版/体验版没有 version 字段，直接显示环境名，别显示空字符串 */
function versionText() {
  try {
    const mp = wx.getAccountInfoSync().miniProgram
    if (mp.envVersion === 'release') return mp.version || '正式版'
    return mp.envVersion === 'trial' ? '体验版' : '开发版'
  } catch (e) {
    return '—'
  }
}

Page({
  data: {
    /** loading | ready | unbound | error */
    scene: 'loading',
    deviceId: '',
    deviceName: '',
    online: false,
    fw: '—',
    cacheText: '—',
    version: versionText()
  },

  /** 解绑是网络写操作，防连点（第二次一定会 404，用户会看到莫名报错） */
  _unbinding: false,

  onLoad() {
    this.load()
  },

  async load() {
    this.setData({ scene: this.data.scene === 'ready' ? this.data.scene : 'loading' })
    try {
      const household = await get(API.householdMe)
      const devices = (household && household.devices) || []
      if (devices.length === 0) {
        this.setData({ scene: 'unbound', deviceId: '' })
        return
      }

      const d = devices[0]
      const cache = d.cache || {}
      this.setData({
        scene: 'ready',
        deviceId: d.device_id,
        deviceName: d.name || '相框',
        online: !!d.online,
        fw: d.fw || '—',
        cacheText: cache.count ? `${cache.count} 张 · ${formatBytes(cache.bytes || 0)}` : formatBytes(cache.bytes || 0)
      })
    } catch (err) {
      console.error('[settings] 加载失败', err)
      this.setData({ scene: 'error' })
    }
  },

  /**
   * 解除绑定。
   *
   * 二次确认是必须的：这是本页唯一的写操作，且后果在相框那边（屏幕回配对页），
   * 误触之后用户在小程序里看不到任何异常，只会觉得「相框怎么不换图了」。
   */
  onUnbind() {
    if (this._unbinding) return
    wx.showModal({
      title: '解除绑定',
      content: `解除后「${this.data.deviceName}」需要重新输入配对码才能收照片。屏幕上的照片会保留。`,
      confirmText: '解除',
      confirmColor: '#D70015',
      success: (res) => {
        if (res.confirm) this.doUnbind()
      }
    })
  },

  async doUnbind() {
    if (this._unbinding || !this.data.deviceId) return
    this._unbinding = true
    wx.showLoading({ title: '正在解除', mask: true })

    try {
      await post(API.deviceUnbind(this.data.deviceId), {})
      wx.hideLoading()
      wx.showToast({ title: '已解除绑定', icon: 'none', duration: 1500 })
      // 用 reLaunch 而不是 navigateBack：首页 onShow 有 30s 刷新节流，
      // 退回去很可能还显示着「在线」的旧卡片，用户会以为解绑失败。
      // eslint-disable-next-line no-undef
      setTimeout(() => wx.reLaunch({ url: '/pages/home/home' }), 600)
    } catch (err) {
      wx.hideLoading()
      console.error('[settings] 解绑失败', err)
      this._unbinding = false
      const msg = err && err.statusCode === 404 ? '这台相框已经不在了' : '解除失败，请检查网络后重试'
      wx.showToast({ title: msg, icon: 'none', duration: 2200 })
      // 404 说明服务端已无此设备，本地状态是过期的，重拉一次让页面与云端对齐
      if (err && err.statusCode === 404) this.load()
    }
  },

  openPrivacy() {
    privacy.openContract()
  },

  goBind() {
    wx.navigateTo({ url: '/pages/bind/bind' })
  }
})
