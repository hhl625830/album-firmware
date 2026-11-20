/**
 * store.js — 跨页面的「数据已变」信号
 *
 * 单例状态只能放 app.globalData，但让每个页面直接读写它，副作用会散成一片没有契约的
 * if。这里只收敛一件事：某个页面的写操作改了服务端数据，用它告诉下一个回到前台的页面
 * 「你手上的列表可能过期了」。
 *
 * 用时间戳而不是布尔：布尔会被先 onShow 的任意页面消费掉，后到的页面拿不到；
 * 时间戳可以和页面自己的「上次加载时间」比较，谁真的过期就对谁生效。
 *
 * 目前两个生产方：
 *   - gallery 删除照片（不标记的话，返回首页那张被删的照片还挂在「最近照片」里）
 *   - upload 单张传完（不标记的话，传完切回首页看不到刚传的那张，得等 30s 节流过期）
 */
function globals() {
  const app = typeof getApp === 'function' ? getApp() : null
  return app && app.globalData ? app.globalData : null
}

/** 标记「照片集合变了」 */
function markAssetsChanged() {
  const g = globals()
  if (g) g.assetsChangedAt = Date.now()
}

/** since 之后是否发生过变化；页面传自己的 _lastLoadAt */
function assetsChangedAfter(since) {
  const g = globals()
  if (!g) return false
  return (g.assetsChangedAt || 0) > (since || 0)
}

module.exports = { markAssetsChanged, assetsChangedAfter }
