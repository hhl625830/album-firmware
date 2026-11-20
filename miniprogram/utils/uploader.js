/**
 * uploader.js — 三层真实上传链路（开发文档 §4.3「上传三步」）
 *
 * 三步：
 *   1. POST /v1/uploads/tickets      拿三层预签名 PUT + upload_id/asset_id
 *   2. PUT  <预签名 URL> × 3         直传对象存储，回读 ETag
 *   3. POST /v1/assets/{id}/confirm  提交 etags，服务端校验后落库
 *
 * 三条不能绕开的平台事实（已查证，不是猜测）：
 *   1. 预签名 PUT 只能用 `wx.request` + `data: ArrayBuffer`。
 *      `wx.uploadFile` 发的是 multipart/form-data，与预签名 PUT 的签名不匹配，用不了。
 *   2. `wx.request` 的 `content-type` 默认是 application/json，而该类型会把 data 做 JSON 序列化。
 *      因此必须显式使用票面下发的 header，绝不能沿用默认值，否则二进制会被改写。
 *   3. 对象存储域名必须进「request 合法域名」，否则 fail 是 url not in domain list。
 *
 * 并发口径：并发单位是**照片**，不是单次 PUT。
 *   一张照片内部三层串行，最多 3 张同时传 → 在途 PUT ≤ 3（LIMITS.CONCURRENT_UPLOAD）。
 *   这样进度是逐张推进的，不会出现「6 个进度条同时卡在 20%」。
 */
const { API } = require('./constants')
const request = require('./request')
const exif = require('./exif')

/** 单层 PUT 超时：1MB 以内的图在弱网下 120s 足够 */
const PUT_TIMEOUT_MS = 120000
/** 票面剩余有效期低于此值就不再开新层的 PUT：签着签着过期比直接换票更糟 */
const TICKET_SAFETY_MS = 5000
/** 整个上传最多换票一次：第二次仍失败说明不是过期问题 */
const MAX_ROUNDS = 2
/** 单层 PUT 在票有效期内最多重试次数（仅传输类错误） */
const PUT_RETRY = 2

/** 内部错误码：签名过期/被拒，需要换票重来。不暴露给 UI */
const EXPIRED = 'EXPIRED'

const LAYER_ORDER = ['L0', 'L1', 'L2']

/** 在途请求登记表：token -> Set<RequestTask>，用于页面卸载时中止 */
const inflight = new Map()

function fail(code, detail) {
  const err = new Error(detail || code)
  err.code = code
  return err
}

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms))
}

function track(token, task) {
  if (!token || !task || typeof task.abort !== 'function') return
  if (!inflight.has(token)) inflight.set(token, new Set())
  inflight.get(token).add(task)
}

function untrack(token, task) {
  const set = inflight.get(token)
  if (!set) return
  set.delete(task)
  if (set.size === 0) inflight.delete(token)
}

/** 中止某个 token 下的全部在途请求（onUnload 必须调用） */
function abort(token) {
  const set = inflight.get(token)
  if (!set) return 0
  let n = 0
  set.forEach((task) => {
    try {
      task.abort()
      n += 1
    } catch (e) {
      /* 已完成的 task 再 abort 会抛，忽略 */
    }
  })
  inflight.delete(token)
  return n
}

/** header 键名大小写不可靠（COS 回的是 ETag，部分网关回 etag），统一按小写比 */
function pickHeader(header, name) {
  if (!header) return ''
  const lower = name.toLowerCase()
  const keys = Object.keys(header)
  for (let i = 0; i < keys.length; i++) {
    if (keys[i].toLowerCase() === lower) return header[keys[i]]
  }
  return ''
}

/**
 * 组装 ticket 请求体。
 *
 * `bytes` 的语义在契约里没写明（示例只有一个数字）。这里按**三层合计落盘字节**发送：
 * 服务端配额扣减与实际存储量一致，也才能校验单张 ≤2MB 的上限。
 * 若后端理解为「原图字节」，双方需对齐后再改，不改会造成配额口径偏差。
 */
function ticketBody(item) {
  const layers = []
  LAYER_ORDER.forEach((name) => {
    const l = item.layers[name]
    if (!l) return
    layers.push({ layer: name, width: l.width, height: l.height })
  })
  const body = {
    filename: item.name,
    content_sha256: item.contentSha256,
    bytes: totalBytes(item),
    layers
  }
  // captured_at 允许为空：取不到 EXIF 拍摄时间时不传该字段，而不是传 null
  if (item.capturedAt) body.captured_at = item.capturedAt
  return body
}

function totalBytes(item) {
  return LAYER_ORDER.reduce((sum, name) => sum + ((item.layers[name] && item.layers[name].bytes) || 0), 0)
}

/** 票面剩余有效期（毫秒）：取所有层里最短的那个 */
function remainingMs(ticket) {
  if (!ticket || !ticket.__fetchedAt) return 0
  const puts = ticket.puts || []
  if (puts.length === 0) return 0
  let minExpire = Infinity
  puts.forEach((p) => {
    const sec = Number(p.expires_in) || 0
    if (sec < minExpire) minExpire = sec
  })
  if (!isFinite(minExpire) || minExpire <= 0) return 0
  return minExpire * 1000 - (Date.now() - ticket.__fetchedAt)
}

/** 单层 PUT，返回 ETag */
function putLayer(url, buf, headers, token) {
  return new Promise((resolve, reject) => {
    let task = null
    task = wx.request({
      url,
      method: 'PUT',
      /*
       * data 必须是 ArrayBuffer 本身：传 typedaray 以外的包装、或漏掉 content-type，
       * 平台会按 JSON 序列化，对象存储收到的就不是图片字节。
       */
      data: buf,
      // 对象存储 200 的响应体为空，按 json 解析会走一遍无意义的 JSON.parse
      dataType: 'text',
      timeout: PUT_TIMEOUT_MS,
      header: Object.assign({}, headers),
      success: (res) => {
        untrack(token, task)
        if (res.statusCode >= 200 && res.statusCode < 300) {
          resolve(pickHeader(res.header, 'etag'))
          return
        }
        /*
         * 401/403/404 几乎只有一个成因：签名过期或策略不匹配。
         * 重试同一个 URL 不会变好，必须换票 —— 归到内部码 EXPIRED。
         */
        const code =
          res.statusCode === 401 || res.statusCode === 403 || res.statusCode === 404
            ? EXPIRED
            : res.statusCode >= 500
            ? 'NETWORK'
            : 'SERVER'
        const e = fail(code, 'put_http_' + res.statusCode)
        e.statusCode = res.statusCode
        reject(e)
      },
      fail: (err) => {
        untrack(token, task)
        const msg = (err && err.errMsg) || ''
        // abort 造成的 fail 不该被当成网络错误重试
        if (/abort/i.test(msg)) {
          const e = fail('ABORTED', msg)
          e.aborted = true
          reject(e)
          return
        }
        const e = fail(/timeout|超时/i.test(msg) ? 'UPLOAD_TIMEOUT' : 'NETWORK', msg)
        e.errMsg = msg
        reject(e)
      }
    })
    track(token, task)
  })
}

/** 带重试的单层上传：只重试传输类错误，业务类错误直接上抛 */
async function putWithRetry(put, buf, token) {
  let lastErr = null
  for (let attempt = 0; attempt <= PUT_RETRY; attempt++) {
    try {
      return await putLayer(put.url, buf, put.headers || {}, token)
    } catch (e) {
      lastErr = e
      if (e.aborted) throw e
      // EXPIRED / SERVER 立即上抛：换票或报错，重试同一个 URL 没有意义
      if (e.code === EXPIRED || e.code === 'SERVER') throw e
      if (attempt === PUT_RETRY) break
      await sleep(400 * Math.pow(2, attempt))
    }
  }
  throw lastErr
}

/** 三步之一：申请票 */
async function requestTicket(item, idemKey) {
  const res = await request.post(API.uploadTickets, ticketBody(item), { idempotencyKey: idemKey })
  if (!res || !res.asset_id) throw fail('SERVER', 'ticket missing asset_id')
  res.__fetchedAt = Date.now()
  return res
}

/** 三步之三：confirm 回填 etags */
async function confirm(assetId, uploadId, etags, idemKey) {
  const res = await request.post(
    API.assetConfirm(assetId),
    { upload_id: uploadId, etags: etags },
    { idempotencyKey: idemKey }
  )
  return res || {}
}

/** 已确认完成的层占多少字节（续传时进度条的起点） */
function etagBytes(item, etags) {
  return LAYER_ORDER.reduce((sum, name) => {
    if (!etags || !etags[name]) return sum
    return sum + ((item.layers[name] && item.layers[name].bytes) || 0)
  }, 0)
}

/** 回调一律不许打断上传：落盘失败是增强能力的失败，不是上传的失败 */
function safeCall(fn, ...args) {
  if (!fn) return
  try {
    fn(...args)
  } catch (e) {
    console.error('[uploader] callback failed', (e && e.message) || e)
  }
}

/**
 * 上传一张照片（含三层）。
 *
 * @param {object} opts
 * @param {object} opts.item          含 name / layers / contentSha256 / capturedAt
 * @param {function} opts.onProgress  (percent, doneBytes, totalBytes)
 * @param {string} opts.token         中止令牌，一般用 item.id
 * @param {object} opts.keys          { ticket, confirm } 幂等键，重试时复用
 * @param {object} [opts.resume]      { ticket, etags } 续传起点；票由 resume.js 还原
 * @param {function} [opts.onTicket]  (ticket, { resuming, etags }) 拿到票（含换票后的新票）
 * @param {function} [opts.onLayerDone] (layer, etags) 每层 PUT 成功，用于落盘 ETag
 */
async function uploadAsset(opts) {
  const { item, onProgress, token, keys, resume: rsm, onTicket, onLayerDone } = opts
  const total = totalBytes(item)
  let best = 0

  const report = (n) => {
    const pct = total > 0 ? Math.min(100, Math.round((n / total) * 100)) : 0
    // 换票重来时不回退进度条，避免视觉上「倒退」
    if (pct > best) best = pct
    if (onProgress) onProgress(best, n, total)
  }

  for (let round = 0; round < MAX_ROUNDS; round++) {
    /*
     * 只有第一轮、且票还没进安全期时才允许续传。
     * 票一旦过期，预签名 URL 全部失效，续传就无从谈起 —— 必须重新申请票，
     * 而重新申请会得到新的 upload_id，等于另一笔上传，旧 ETag 全部作废。
     */
    const resumeTicket =
      round === 0 && rsm && rsm.ticket && remainingMs(rsm.ticket) >= TICKET_SAFETY_MS
        ? rsm.ticket
        : null

    // 换票必须用新的幂等键：服务端按幂等键重放首次结果，
    // 沿用旧键拿回来的还是那张已经过期的票。
    const ticketKey = round === 0 ? keys.ticket : keys.ticket + '_r' + round
    const ticket = resumeTicket || (await requestTicket(item, ticketKey))

    // 去重命中：服务端已有同 content_sha256 的资产，不下发 puts，也不需要 confirm
    if (ticket.deduped) {
      report(total)
      return {
        assetId: ticket.asset_id,
        uploadId: ticket.upload_id || '',
        deduped: true,
        etags: {},
        resumed: false
      }
    }

    const puts = ticket.puts || []
    const etags = resumeTicket ? Object.assign({}, (rsm.etags || {})) : {}
    let done = resumeTicket ? etagBytes(item, etags) : 0

    // 续传时先把起点报出去：进入页面就该看到 70%，而不是从 0 重新爬。
    // 全新上传不报 0%，多一次无意义的回调只会让上层白刷一次视图。
    if (done > 0) report(done)

    safeCall(onTicket, ticket, { resuming: !!resumeTicket, etags: Object.assign({}, etags) })

    let retryRound = false

    for (let i = 0; i < puts.length; i++) {
      const put = puts[i]
      const layer = put.layer
      const meta = item.layers[layer]
      if (!meta) {
        // 票面下发了我们没有的层：契约/实现不一致，属于必须暴露的问题
        throw fail('SERVER', 'unknown layer ' + layer)
      }

      // 该层上次已经传完：跳过，不重复消耗流量
      if (etags[layer]) continue

      /*
       * 每层开始前检查一次票：三层串行，第一层成功不代表第三层还在有效期内。
       * 留 5s 余量（签名本身有网络传输耗时），不足就换票，别等 PUT 发出去才被 403 打回。
       */
      if (remainingMs(ticket) < TICKET_SAFETY_MS) {
        retryRound = true
        break
      }

      const buf = await exif.readAll(meta.path)
      try {
        const etag = await putWithRetry(put, buf, token)
        if (!etag) {
          /*
           * 没有 ETag 就无法 confirm —— 服务端要靠它校验上传完整性。
           * 少数网关会把 ETag 放在 body 或 x-cos-hash-crc64ecma 里，
           * 这里不猜，直接报错，让问题在联调期就暴露。
           */
          throw fail('SERVER', 'missing etag: ' + layer)
        }
        etags[layer] = etag
        done += meta.bytes || 0
        report(done)
        safeCall(onLayerDone, layer, Object.assign({}, etags))
      } catch (e) {
        if (e.aborted) throw e
        if (e.code === EXPIRED) {
          // 签名过期：换票后从第一层重来（下面 retryRound 分支会把进度与 ETag 全部作废）
          retryRound = true
          break
        }
        throw e
      }
    }

    if (retryRound) {
      if (round === MAX_ROUNDS - 1) {
        /*
         * 两轮都没传完：手上的 ETag 属于作废的 upload_id，标出来让调用方清掉记录，
         * 否则下次续传会拿旧 ETag 配新票，confirm 必然被拒。
         */
        const e = fail('UPLOAD_TIMEOUT', 'ticket expired twice')
        e.staleTicket = true
        throw e
      }
      continue
    }

    const res = await confirm(ticket.asset_id, ticket.upload_id, etags, keys.confirm)
    return {
      assetId: ticket.asset_id,
      uploadId: ticket.upload_id,
      deduped: false,
      etags,
      resumed: !!resumeTicket,
      uploadStatus: (res && res.upload_status) || 'verified',
      indexStatus: (res && res.index_status) || 'queued'
    }
  }

  throw fail('UPLOAD_TIMEOUT', 'max rounds exceeded')
}

/**
 * 并发池：同时最多 limit 个 worker。
 * 单位是照片，不是 PUT（见文件头说明）。
 */
function runPool(items, limit, worker) {
  const queue = items.slice()
  const size = Math.max(1, Math.min(limit || 1, queue.length || 1))

  const next = () => {
    if (queue.length === 0) return Promise.resolve()
    const item = queue.shift()
    return Promise.resolve()
      .then(() => worker(item))
      .then(
        () => next(),
        // 单个失败不能中断整批：其余照片必须继续传完
        () => next()
      )
  }

  const lanes = []
  for (let i = 0; i < size; i++) lanes.push(next())
  return Promise.all(lanes)
}

/** 生成一组幂等键：同一次上传的重试必须复用，跨次重试才换新 */
function makeKeys() {
  return {
    ticket: request.makeIdempotencyKey(),
    confirm: request.makeIdempotencyKey()
  }
}

module.exports = {
  uploadAsset,
  runPool,
  makeKeys,
  abort
}
