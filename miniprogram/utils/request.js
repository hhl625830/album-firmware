/**
 * request.js — 网络层
 *
 * 三条硬约束（来自技术方案与开发文档 §4.1）：
 *   1. household_id 一律由会话派生，请求体出现即拒绝 —— 这里做前端拦截
 *   2. 写接口必须带 Idempotency-Key，重放返回首次结果
 *   3. token 过期自动续期，只重试一次
 */
const { getApiBase } = require('./constants')
const auth = require('./auth')

const FORBIDDEN_KEYS = ['household_id', 'householdId']

/** 递归检查请求体是否混入归属字段（深度限制 4 层足够覆盖业务结构） */
function hasHouseholdId(obj, depth = 0) {
  if (!obj || typeof obj !== 'object' || depth > 4) return false
  return Object.keys(obj).some(
    (k) => FORBIDDEN_KEYS.indexOf(k) >= 0 || hasHouseholdId(obj[k], depth + 1)
  )
}

/** 幂等键：时间戳 + 随机串，同一次写操作的多次重试复用同一个 */
function makeIdempotencyKey() {
  return 'mp_' + Date.now() + '_' + Math.random().toString(36).slice(2, 10)
}

function buildError(statusCode, body) {
  const err = new Error((body && body.message) || '请求失败')
  err.statusCode = statusCode
  err.code = (body && body.code) || 'UNKNOWN'
  err.traceId = (body && body.trace_id) || ''
  return err
}

function doRequest(options) {
  const { path, method = 'GET', data, header = {}, idempotencyKey } = options
  const token = auth.getToken()

  const headers = Object.assign(
    { 'Content-Type': 'application/json' },
    token ? { Authorization: 'Bearer ' + token } : {},
    method !== 'GET' && idempotencyKey ? { 'Idempotency-Key': idempotencyKey } : {},
    header
  )

  return new Promise((resolve, reject) => {
    wx.request({
      url: getApiBase() + path,
      method,
      data,
      header: headers,
      timeout: 15000,
      success: (res) => {
        if (res.statusCode >= 200 && res.statusCode < 300) {
          resolve(res.data)
          return
        }
        reject(buildError(res.statusCode, res.data))
      },
      fail: (err) => {
        const e = new Error('网络中断')
        e.code = 'NETWORK'
        e.statusCode = 0
        e.raw = err
        reject(e)
      }
    })
  })
}

function request(options) {
  if (options.data && hasHouseholdId(options.data)) {
    return Promise.reject(
      new Error('禁止在请求体传入 household_id：归属一律由会话派生（开发文档 §4.1）')
    )
  }

  const idempotencyKey = options.method && options.method !== 'GET'
    ? options.idempotencyKey || makeIdempotencyKey()
    : undefined

  return doRequest(Object.assign({}, options, { idempotencyKey })).catch((err) => {
    /*
     * 401 一律强制换票，不看本地有效期。
     *
     * 本地 expires_at 只是「我们以为的有效期」：密钥轮换、家庭重新绑定、服务端吊销
     * 都会让一张本地看着还新鲜的令牌直接失效。此时走 ensureSession() 会原样返回
     * 同一个 token，重试必然再 401 —— 用户看到的是「怎么点都失败」。
     */
    if (err.statusCode === 401 && !options._retried) {
      return auth
        .refreshNow()
        .then(() => doRequest(Object.assign({}, options, { idempotencyKey, _retried: true })))
    }
    throw err
  })
}

function get(path, data) {
  return request({ path, method: 'GET', data })
}

function post(path, data, options = {}) {
  return request(Object.assign({ path, method: 'POST', data }, options))
}

/**
 * DELETE。没有请求体，但要带幂等键：中间层重发同一个 DELETE 不该被当成两次删除。
 * 服务端对已删资产一律返回 404，不做「已删也返回成功」的伪装（见 gallery 的收尾逻辑）。
 */
function del(path) {
  return request({ path, method: 'DELETE' })
}

module.exports = {
  request,
  get,
  post,
  del,
  makeIdempotencyKey
}
