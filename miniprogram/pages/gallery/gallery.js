/**
 * gallery.js — 全部照片
 *
 * 分页用游标（`next_cursor`），不用 offset：相册顶部随时会插入新照片，
 * offset 分页在「一边翻页一边有新图」时必然出现重复行或漏行。
 *
 * 三条交互边界：
 *   - 点击 = 预览（只读，不改任何状态）；
 *   - 长按 = 「设为相框当前照片」/「从相册删除」（写操作必须多一步确认手感，
 *     不能和预览共用单击）；
 *   - 删除是软删：服务端同时作废指向它的未执行命令，但**相框本地缓存不会清**，
 *     屏上那张会一直留到推下一张 —— 文案必须照实说，否则用户会以为屏也黑了。
 */
const { API } = require('../../utils/constants')
const { get, del } = require('../../utils/request')
const { resolveAssetBadge, formatRelative } = require('../../utils/format')
const command = require('../../utils/command')
const store = require('../../utils/store')

/** 一页 30：3 列网格正好 10 行，超一屏再触发加载，不会空着一大片 */
const PAGE_SIZE = 30

/** 长按菜单项：破坏性动作放最后，且不用 itemColor（那是全局色，会把两项都染红） */
const ACTIONS = ['设为相框当前照片', '从相册删除']

Page({
  data: {
    /** loading | ready | error */
    scene: 'loading',
    items: [],
    noMore: false,
    loadingMore: false
  },

  _cursor: null,
  _loading: false,
  /** 删除单飞：确认弹窗关掉到请求返回之间，用户可能去长按另一张 */
  _deleting: false,
  /** 下发单飞：见 pushDisplay */
  _pushing: false,

  onLoad() {
    this.refresh()
  },

  onPullDownRefresh() {
    this.refresh().then(() => wx.stopPullDownRefresh())
  },

  onReachBottom() {
    this.loadMore()
  },

  /* ------------------------------------------------------------ 加载 */

  async refresh() {
    if (this._loading) return
    this._loading = true
    this.setData({ scene: this.data.items.length ? this.data.scene : 'loading' })

    try {
      const res = await get(API.assets, { limit: PAGE_SIZE })
      const list = this.decorate((res && res.items) || [])
      this._cursor = (res && res.next_cursor) || null
      this.setData({
        scene: 'ready',
        items: list,
        noMore: !this._cursor,
        loadingMore: false
      })
    } catch (err) {
      console.error('[gallery] 加载失败', err)
      // 已有数据时不要把整页打成错误态：用户正看着照片，翻页失败只需底部提示
      if (this.data.items.length === 0) this.setData({ scene: 'error' })
      else wx.showToast({ title: '加载失败，请重试', icon: 'none' })
    } finally {
      this._loading = false
    }
  },

  async loadMore() {
    if (this._loading || !this._cursor || this.data.noMore) return
    this._loading = true
    this.setData({ loadingMore: true })

    try {
      const res = await get(API.assets, { limit: PAGE_SIZE, cursor: this._cursor })
      const more = this.decorate((res && res.items) || [])
      this._cursor = (res && res.next_cursor) || null
      this.setData({
        items: this.data.items.concat(more),
        noMore: !this._cursor,
        loadingMore: false
      })
    } catch (err) {
      console.error('[gallery] 翻页失败', err)
      this.setData({ loadingMore: false })
      wx.showToast({ title: '加载失败，请重试', icon: 'none' })
    } finally {
      this._loading = false
    }
  },

  /** 挂上展示字段：胶囊判定顺序是契约，统一走 format.resolveAssetBadge，不在这里另写一套 */
  decorate(list) {
    return list.map((item) => {
      const badge = resolveAssetBadge(item)
      return Object.assign({}, item, {
        badgeKey: badge.key,
        badgeText: badge.text,
        timeText: formatRelative(item.created_at)
      })
    })
  },

  retry() {
    this.refresh()
  },

  goUpload() {
    wx.switchTab({ url: '/pages/upload/upload' })
  },

  /* ------------------------------------------------------------ 预览 */

  /**
   * 点击预览。
   *
   * 先判**点中的这一张**有没有图，而不是「整个列表里有没有图」：
   * 索引中的照片 thumb_url 是空的，若只判列表非空就会打开预览器并跳去第一张
   * —— 用户点的是 A 的占位块，看到的是 B 的大图。
   */
  onPreview(e) {
    const index = e.currentTarget.dataset.index
    const current = this.data.items[index] || {}
    if (!current.thumb_url) {
      wx.showToast({ title: '这张照片还在处理中', icon: 'none' })
      return
    }
    const urls = this.data.items.map((i) => i.thumb_url).filter(Boolean)
    wx.previewImage({ urls, current: current.thumb_url })
  },

  /* ------------------------------------------------------------ 长按菜单 */

  onActions(e) {
    const index = e.currentTarget.dataset.index
    const item = this.data.items[index]
    if (!item) return

    wx.showActionSheet({
      itemList: ACTIONS,
      success: (res) => {
        if (res.tapIndex === 0) this.pushDisplay(item)
        else if (res.tapIndex === 1) this.confirmDelete(item)
      },
      fail: () => {}
    })
  },

  async pushDisplay(item) {
    /*
     * 单飞：连点或反复长按同一张会连发多条 show_assets 命令。
     * 每条都带新 generation，设备按序执行 —— 屏上会来回翻，
     * 用户以为相框坏了。chat 页早就有 _pushing，这里必须一致。
     */
    if (this._pushing) return
    this._pushing = true
    wx.showLoading({ title: '正在发送', mask: true })
    try {
      const result = await command.pushDisplay({ assetId: item.asset_id })
      wx.hideLoading()
      // 离线不是失败：命令已受理，等相框上线自取（pushedText 把「已设置」与「已排队」分成两句）
      wx.showToast({ title: command.pushedText(result), icon: 'none', duration: 2000 })
    } catch (err) {
      wx.hideLoading()
      console.error('[gallery] 设置失败', err)
      const d = command.describeError(err)
      wx.showToast({ title: d.toast, icon: 'none', duration: 2000 })
      // 设备不存在多半是刚被解绑，清缓存让下次点击重新取摘要
      if (d.code === 'DEVICE_NOT_FOUND') command.resetCache()
    } finally {
      this._pushing = false
    }
  },

  /* ------------------------------------------------------------ 删除 */

  /**
   * 删除前的确认。
   *
   * 文案必须点出「相框上还会显示」—— 删除只改云端，设备本地缓存按容量淘汰，
   * 不会因为云端删了就把屏上的图撤掉。不说这句，用户删完盯着相框会以为没删成功。
   */
  confirmDelete(item) {
    wx.showModal({
      title: '删除这张照片？',
      content: '删除后家里人都看不到这张了。相框上如果正显示它，会留到你推下一张。',
      confirmText: '删除',
      confirmColor: '#D70015',
      success: (res) => {
        if (res.confirm) this.doDelete(item.asset_id)
      }
    })
  },

  async doDelete(assetId) {
    if (this._deleting || !assetId) return
    this._deleting = true
    wx.showLoading({ title: '正在删除', mask: true })

    try {
      await del(API.assetDelete(assetId))
      wx.hideLoading()
      this.dropItem(assetId)
      wx.showToast({ title: '已删除', icon: 'none', duration: 1500 })
    } catch (err) {
      wx.hideLoading()
      // 404 = 服务端已经没有这张（别的成员删过，或上一次请求其实成功了只是没收到回执）。
      // 本地列表是过期视图，按「已删」收尾；提示失败会让用户对着一个点不动的项反复点。
      if (err && err.statusCode === 404) {
        this.dropItem(assetId)
        wx.showToast({ title: '这张已经不在了', icon: 'none', duration: 1500 })
        return
      }
      console.error('[gallery] 删除失败', err)
      wx.showToast({ title: '删除失败，请重试', icon: 'none' })
    } finally {
      this._deleting = false
    }
  },

  /**
   * 从本地列表摘掉一项。
   *
   * 按 asset_id 找，不按长按时记下的下标：请求在途期间列表可能已被下拉刷新替换，
   * 旧下标会指向另一张照片 —— 用户删 A，看到消失的是 B。
   * 也不整页 refresh：会丢滚动位置并重置游标，翻到第 5 页的人会被弹回顶部。
   */
  dropItem(assetId) {
    const items = this.data.items.filter((i) => i.asset_id !== assetId)
    if (items.length === this.data.items.length) return
    this.setData({ items })
    // 首页的「最近照片」和封面是同一份数据的另一份拷贝，不标记的话返回首页还挂着它
    store.markAssetsChanged()
  }
})
