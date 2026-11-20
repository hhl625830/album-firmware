/**
 * format.js — 展示层格式化
 */

/** 字节 → 人类可读，保留一位小数 */
function formatBytes(bytes) {
  if (!bytes || bytes < 0) return '0 MB'
  const mb = bytes / (1024 * 1024)
  if (mb >= 1024) return (mb / 1024).toFixed(1) + ' GB'
  return mb >= 10 ? Math.round(mb) + ' MB' : mb.toFixed(1) + ' MB'
}

/** 相对时间，只到「小时」粒度，超过 1 天显示日期 */
function formatRelative(iso) {
  if (!iso) return ''
  const t = new Date(iso).getTime()
  if (isNaN(t)) return ''
  const diff = Date.now() - t
  const min = Math.floor(diff / 60000)
  if (min < 1) return '刚刚'
  if (min < 60) return min + ' 分钟前'
  const hour = Math.floor(min / 60)
  if (hour < 24) return hour + ' 小时前'
  const d = new Date(t)
  return d.getMonth() + 1 + '月' + d.getDate() + '日'
}

/**
 * 照片状态徽标 —— 判定顺序是契约，不可调换
 *
 * upload_status 与 index_status 是两条独立状态机（技术方案 §7）：
 *   上传失败 → 优先显示（照片根本没到云端）
 *   index ready → 可搜
 *   index failed → 识别失败（能显示但不能被搜到）
 *   其余 → 索引中
 */
function resolveAssetBadge(asset) {
  if (!asset) return { key: 'indexing', text: '索引中' }
  if (asset.upload_status === 'failed') return { key: 'upload_failed', text: '上传失败' }
  if (asset.index_status === 'ready') return { key: 'ready', text: '可搜' }
  if (asset.index_status === 'failed') return { key: 'index_failed', text: '识别失败' }
  return { key: 'indexing', text: '索引中' }
}

module.exports = {
  formatBytes,
  formatRelative,
  resolveAssetBadge
}
