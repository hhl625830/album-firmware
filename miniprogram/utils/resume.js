/**
 * resume.js — 上传续传记录（开发文档 §6.3「上传中断后按 upload_id 续传，重进页面能恢复进度」）
 *
 * 为什么必须落本地存储：
 *   `upload_id` / `asset_id` 是服务端生成的，前端一旦丢掉就再也 confirm 不回同一笔上传；
 *   而已 PUT 成功的层如果不记 ETag，重进页面后 confirm 会因「etags 不全」被拒，
 *   只能整笔重传 —— 交付的「恢复进度」其实是 0。
 *
 * 能存什么、不能存什么：
 *   存：upload_id / asset_id / 票面 PUT 地址 / 已完成层的 ETag / 三层本地文件路径与字节数
 *   不存：household_id（§6.3 硬约束，归属一律由会话派生）、原图路径（续传用不到，少留一份可关联信息）
 *
 * 续传粒度是「层」，不是字节：
 *   PUT 是整对象覆盖，契约也没给分片上传，所以层内无法断点；
 *   但 L0/L1/L2 是三个独立对象，已完成的层可以整层跳过。这才是「按 upload_id 续传」的真实含义。
 *
 * 票过期怎么办：
 *   契约没有「续签同一 upload_id」的接口（只有 POST /v1/uploads/tickets 新建）。
 *   票一过期，旧 upload_id 就无 URL 可用，只能重新申请票 —— upload_id 会变。
 *   因此记录带 expiresAt，过期即降级为普通重传，不假装还能续。
 */
const { LAYERS } = require('./constants')
const { formatBytes } = require('./format')

const STORAGE_KEY = 'upload_resume_v1'
const RECORD_VERSION = 1
/** 最多保留 20 条：单条 ~3KB，远离 1MB/键 的上限，也避免无限积累 */
const MAX_RECORDS = 20
/** 超过 24h 的记录直接丢弃：临时文件早被系统清理，续传已无意义 */
const MAX_AGE_MS = 24 * 60 * 60 * 1000

const LAYER_ORDER = Object.keys(LAYERS)

function now() {
  return Date.now()
}

/** 生成稳定的本地记录键。用随机串而不是自增序号：序号在小程序重启后会重来，会撞键 */
function makeKey() {
  return 'rk_' + now() + '_' + Math.random().toString(36).slice(2, 8)
}

function readAll() {
  try {
    const v = wx.getStorageSync(STORAGE_KEY)
    return Array.isArray(v) ? v : []
  } catch (e) {
    console.error('[resume] 读取失败', (e && e.message) || e)
    return []
  }
}

function writeAll(list) {
  try {
    wx.setStorageSync(STORAGE_KEY, list)
    return true
  } catch (e) {
    // 存储写失败不能影响上传本身：续传是增强能力，不是主链路
    console.error('[resume] 写入失败', (e && e.message) || e)
    return false
  }
}

function save(record) {
  if (!record || !record.key) return false
  const all = readAll().filter((r) => r && r.key !== record.key)
  all.push(record)
  all.sort((a, b) => (b.createdAt || 0) - (a.createdAt || 0))
  return writeAll(all.slice(0, MAX_RECORDS))
}

/** 局部更新（主要是 etags）。记录不存在时静默跳过 —— 已被确认删除的不能复活 */
function patch(key, part) {
  if (!key) return false
  const all = readAll()
  let hit = false
  const next = all.map((r) => {
    if (!r || r.key !== key) return r
    hit = true
    return Object.assign({}, r, part)
  })
  if (!hit) return false
  return writeAll(next)
}

function remove(key) {
  if (!key) return false
  const all = readAll()
  const next = all.filter((r) => r && r.key !== key)
  if (next.length === all.length) return false
  return writeAll(next)
}

/** 按本地键取一条记录（换票重写时用它保住 createdAt，避免「年龄」被刷回 0） */
function find(key) {
  if (!key) return null
  const all = readAll()
  for (let i = 0; i < all.length; i++) {
    if (all[i] && all[i].key === key) return all[i]
  }
  return null
}

function clear() {
  try {
    wx.removeStorageSync(STORAGE_KEY)
  } catch (e) {
    /* 忽略 */
  }
}

/** 文件是否还在。临时文件被系统回收是最常见的续传失败原因，必须实探，不能只信记录 */
function probe(path) {
  return new Promise((resolve) => {
    if (!path) {
      resolve(false)
      return
    }
    const fs = wx.getFileSystemManager()
    fs.stat({
      path,
      success: () => resolve(true),
      fail: () => {
        /*
         * 少数基础库对「临时文件」不支持 stat，退回读 1 字节。
         * 这条路径与 exif.readAll 用的是同一个 API，已被真机验证可用。
         */
        fs.readFile({
          filePath: path,
          position: 0,
          length: 1,
          success: () => resolve(true),
          fail: () => resolve(false)
        })
      }
    })
  })
}

/** 三层文件是否齐全。缺任何一层都无法 confirm（etags 必须三层齐全） */
function filesOk(record) {
  const paths = record.paths || {}
  const targets = LAYER_ORDER.map((l) => paths[l]).filter(Boolean)
  if (targets.length === 0) return Promise.resolve(false)
  return Promise.all(targets.map(probe)).then((res) => res.every(Boolean))
}

/** 票面最短有效期（毫秒）。三层各自有 expires_in，取最短的那个 */
function minExpireMs(puts) {
  let min = Infinity
  ;(puts || []).forEach((p) => {
    const sec = Number(p.expires_in) || 0
    if (sec < min) min = sec
  })
  return isFinite(min) && min > 0 ? min * 1000 : 0
}

/**
 * 用票面构造记录。
 *
 * @param {object} item   含 layers / contentSha256 / name / capturedAt / size
 * @param {string} key    本地记录键
 * @param {object} ticket 服务端票面
 * @param {object} etags  当前已完成的层
 * @param {object} base   同一笔上传的原记录（保留 createdAt，避免续传把「年龄」刷新成 0）
 */
function fromTicket(item, key, ticket, etags, base) {
  const puts = (ticket.puts || []).map((p) => ({
    layer: p.layer,
    url: p.url,
    headers: p.headers || {},
    expires_in: p.expires_in
  }))
  const span = minExpireMs(puts)
  const fetchedAt = ticket.__fetchedAt || now()
  const paths = {}
  const bytes = {}
  const dims = {}
  const layers = item.layers || {}
  LAYER_ORDER.forEach((name) => {
    const m = layers[name]
    if (!m) return
    paths[name] = m.path
    bytes[name] = m.bytes || 0
    dims[name] = { width: m.width, height: m.height }
  })
  return {
    v: RECORD_VERSION,
    key,
    uploadId: ticket.upload_id || '',
    assetId: ticket.asset_id || '',
    sha: item.contentSha256 || '',
    name: item.name || '',
    capturedAt: item.capturedAt || '',
    originSize: item.size || 0,
    createdAt: (base && base.createdAt) || now(),
    // 0 表示票面没给有效期，按「不可续传」处理，不许当成永久有效
    expiresAt: span > 0 ? fetchedAt + span : 0,
    puts,
    etags: etags || {},
    paths,
    bytes,
    dims
  }
}

/**
 * 把记录还原成 uploader 认识的票对象。
 * `__fetchedAt` 用 expiresAt 反推，保证 uploader 里的剩余有效期计算与记录一致。
 */
function ticketOf(record) {
  if (!record || !record.uploadId || !record.puts || record.puts.length === 0) return null
  if (!record.expiresAt || record.expiresAt <= now()) return null
  const span = minExpireMs(record.puts)
  if (span <= 0) return null
  return {
    upload_id: record.uploadId,
    asset_id: record.assetId,
    deduped: false,
    puts: record.puts,
    __fetchedAt: record.expiresAt - span
  }
}

function layerBytesOf(record, etags) {
  return LAYER_ORDER.reduce((sum, name) => {
    if (!etags || !etags[name]) return sum
    return sum + ((record.bytes && record.bytes[name]) || 0)
  }, 0)
}

function totalBytesOf(record) {
  return LAYER_ORDER.reduce((sum, name) => sum + ((record.bytes && record.bytes[name]) || 0), 0)
}

/**
 * 记录 → 页面列表项。
 *
 * 注意 `ticket` 可能是 null（票已过期）：此时仍是「待上传」，只是不能续传，
 * 点上传会重新申请票走完整链路。界面不能因此显示成「失败」。
 */
function toItem(record) {
  const layers = {}
  LAYER_ORDER.forEach((name) => {
    if (!record.paths || !record.paths[name]) return
    const d = (record.dims && record.dims[name]) || {}
    layers[name] = {
      path: record.paths[name],
      bytes: (record.bytes && record.bytes[name]) || 0,
      width: d.width || 0,
      height: d.height || 0
    }
  })

  const total = totalBytesOf(record)
  const doneBytes = layerBytesOf(record, record.etags)
  const resumable = !!ticketOf(record)

  return {
    id: 'r_' + record.key,
    resumeKey: record.key,
    /* 有票才有续传能力；无票进普通上传 */
    ticket: resumable ? ticketOf(record) : null,
    etags: resumable ? Object.assign({}, record.etags || {}) : {},
    name: record.name || '照片',
    /* 列表缩略图用 L2（320×192），别拿 L0 当缩略图白耗内存 */
    path: (record.paths && (record.paths.L2 || record.paths.L0)) || '',
    size: record.originSize || 0,
    sizeText: formatBytes(record.originSize || 0),
    status: 'pending',
    progress: total > 0 ? Math.round((doneBytes / total) * 100) : 0,
    layers,
    contentSha256: record.sha || '',
    capturedAt: record.capturedAt || '',
    /* 展示已完成层的字节，让「已传一半」在进入页面时即可见 */
    derivedText: total > 0 ? '三层 ' + formatBytes(total) : '',
    errorCode: '',
    errorText: '',
    retryable: true
  }
}

/**
 * 读出可恢复的记录。
 *
 * 返回 restorable（文件齐全，可进列表）与 lost（文件已被系统清理）。
 * lost 由调用方展示成「原图已失效，请重新选择」并给「移除」，不静默吞掉 ——
 * 用户明确选过这些照片，突然消失比报错更糟。
 */
function load() {
  const all = readAll()
  const keep = []
  const restorable = []
  const lost = []
  const t = now()

  return all
    .reduce(
      (chain, r) =>
        chain.then(() => {
          if (!r || r.v !== RECORD_VERSION || !r.key) return
          // 超龄：临时文件必然已被回收，不再实探，直接清掉
          if (t - (r.createdAt || 0) > MAX_AGE_MS) return
          return filesOk(r).then((ok) => {
            if (ok) {
              keep.push(r)
              restorable.push(r)
            } else {
              lost.push(r)
            }
          })
        }),
      Promise.resolve()
    )
    .then(() => {
      writeAll(keep)
      return { restorable, lost }
    })
}

module.exports = {
  makeKey,
  save,
  patch,
  remove,
  find,
  clear,
  load,
  fromTicket,
  ticketOf,
  toItem,
  probe,
  layerBytesOf,
  totalBytesOf,
  STORAGE_KEY,
  MAX_RECORDS,
  MAX_AGE_MS
}
