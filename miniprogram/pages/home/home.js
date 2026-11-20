/**
 * home.js — 相框状态页
 *
 * 设计规格：docs/design/pages/home-v1.0.md
 * 数据来源：GET /v1/households/me（设备摘要）、GET /v1/assets?limit=6（最近照片）
 */
const { API } = require('../../utils/constants')
const { get } = require('../../utils/request')
const { formatBytes, resolveAssetBadge } = require('../../utils/format')
const store = require('../../utils/store')

/** 切回页面的刷新节流，避免反复 onShow 打爆接口（E-07） */
const REFRESH_THROTTLE = 30 * 1000

Page({
  data: {
    /** loading | ready | unbound | error */
    scene: 'loading',
    deviceName: '',
    online: false,
    coverUrl: '',
    fw: '—',
    cacheCount: '0 张',
    cacheText: '0 MB',
    photos: []
  },

  _lastLoadAt: 0,
  _loading: false,

  onLoad() {
    this.load(true)
  },

  onShow() {
    /*
     * 刚在照片列表里删过图、或刚传完一张：本地列表已经过期，30s 节流必须让路 ——
     * 否则用户删掉一张返回首页，那张还挂在「最近照片」里，看着像没删成功。
     */
    if (store.assetsChangedAfter(this._lastLoadAt)) {
      this.load(false)
      return
    }
    if (Date.now() - this._lastLoadAt < REFRESH_THROTTLE) return
    this.load(false)
  },

  onPullDownRefresh() {
    this.load(false).then(() => wx.stopPullDownRefresh())
  },

  async load(showSkeleton) {
    if (this._loading) return
    this._loading = true
    this._lastLoadAt = Date.now()
    if (showSkeleton) this.setData({ scene: 'loading' })

    try {
      const [household, assets] = await Promise.all([
        get(API.householdMe),
        get(API.assets, { limit: 6 })
      ])
      this.applyData(household, assets)
    } catch (err) {
      console.error('[home] 加载失败', err)
      this.setData({ scene: 'error' })
    } finally {
      this._loading = false
    }
  },

  applyData(household, assets) {
    /*
     * 把摘要写进 globalData —— utils/command.js 早就在读这个位置（「复用首页已拉到的缓存」），
     * 但从来没有人写，那个缓存一直是 null，等于每次下发命令都白打一次 /households/me。
     * 写在这里而不是写进 app.js：只有真正拉到数据的地方才知道数据是什么。
     */
    const app = typeof getApp === 'function' ? getApp() : null
    if (app && app.globalData) app.globalData.household = household

    const devices = (household && household.devices) || []
    if (devices.length === 0) {
      this.setData({ scene: 'unbound' })
      return
    }

    const device = devices[0]
    const cache = device.cache || {}
    const rawPhotos = (assets && assets.items) || []

    const photos = rawPhotos.map((item) => {
      const badge = resolveAssetBadge(item)
      return Object.assign({}, item, {
        badgeKey: badge.key,
        badgeText: badge.text
      })
    })

    /*
     * 「当前展示」取 device.now_showing —— 设备 ack 过的最后一张，不是「最近上传的一张」。
     * 两者在「传了新照片但没推给相框」时完全不同，用后者等于给用户看一个假的相框画面。
     * now_showing 为空（从未成功下发过）才退到最近一张：卡片上的小图只是视觉填充，
     * 不是「相框正在显示这张」的声明，所以兜底不会误导人。
     */
    const showing = device.now_showing || null
    const coverUrl = (showing && showing.thumb_url) || ''

    this.setData({
      scene: 'ready',
      deviceName: device.name || '相框',
      online: !!device.online,
      coverUrl: coverUrl || (photos.length && photos[0].thumb_url) || '',
      fw: device.fw || '—',
      cacheCount: (cache.count || 0) + ' 张',
      cacheText: formatBytes(cache.bytes || 0),
      photos: photos
    })
  },

  /** 主按钮：去传图 */
  goUpload() {
    wx.switchTab({ url: '/pages/upload/upload' })
  },

  /** 次按钮：去对话 */
  goChat() {
    wx.switchTab({ url: '/pages/chat/chat' })
  },

  /** 未绑定态：去配对页（小程序出码 / 相框输码） */
  goBind() {
    wx.navigateTo({ url: '/pages/bind/bind' })
  },

  /** 状态卡：进设置（解绑、隐私、版本） */
  goSettings() {
    wx.navigateTo({ url: '/pages/settings/settings' })
  },

  /** 「全部」入口：照片列表（游标分页） */
  goAll() {
    wx.navigateTo({ url: '/pages/gallery/gallery' })
  },

  retry() {
    this.load(true)
  }
})
