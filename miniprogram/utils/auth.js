/**
 * auth.js — 登录态管理
 *
 * 契约（开发文档 §4.1）：
 *   小程序 Authorization: Bearer <session_jwt>，30min 有效，refresh 30d
 *
 * 注意：code 只能发到服务端换 session_key，前端不接触 session_key。
 */
const { API, getApiBase } = require('./constants')

const STORAGE_KEY = 'session'

/** 内存缓存的会话，避免每次请求读存储 */
let sessionCache = null
/** 并发登录去重：多个请求同时发现过期时只登录一次 */
let loginPromise = null

function getBase() {
  return getApiBase()
}

function getSession() {
  if (sessionCache) return sessionCache
  sessionCache = wx.getStorageSync(STORAGE_KEY) || null
  return sessionCache
}

function getToken() {
  const s = getSession()
  return s && s.token ? s.token : ''
}

/** 提前 60s 视为过期，避免请求途中失效 */
function isExpired(session) {
  if (!session || !session.expires_at) return true
  return Date.now() >= session.expires_at - 60 * 1000
}

function saveSession(session) {
  sessionCache = session
  wx.setStorageSync(STORAGE_KEY, session)
}

function clearSession() {
  sessionCache = null
  wx.removeStorageSync(STORAGE_KEY)
}

function wxLogin() {
  return new Promise((resolve, reject) => {
    wx.login({
      success: (res) => (res.code ? resolve(res.code) : reject(new Error('wx.login 未返回 code'))),
      fail: reject
    })
  })
}

/** 裸请求，不经过 request.js，避免与其循环依赖 */
function post(path, data, headers) {
  return new Promise((resolve, reject) => {
    wx.request({
      url: getBase() + path,
      method: 'POST',
      data,
      header: Object.assign({ 'Content-Type': 'application/json' }, headers),
      timeout: 15000,
      success: (res) => {
        if (res.statusCode >= 200 && res.statusCode < 300) resolve(res.data)
        else reject(Object.assign(new Error('登录失败'), { statusCode: res.statusCode, body: res.data }))
      },
      fail: reject
    })
  })
}

/** 用 code 换会话 */
async function login() {
  const code = await wxLogin()
  const res = await post(API.login, { code })
  // 服务端返回 { token, refresh_token, expires_in }
  const session = {
    token: res.token,
    refreshToken: res.refresh_token,
    expires_at: Date.now() + (res.expires_in || 1800) * 1000
  }
  saveSession(session)
  return session
}

/** 用 refresh_token 续期 */
async function refresh() {
  const s = getSession()
  if (!s || !s.refreshToken) return login()
  const res = await post(API.refresh, { refresh_token: s.refreshToken })
  const session = {
    token: res.token,
    refreshToken: res.refresh_token || s.refreshToken,
    expires_at: Date.now() + (res.expires_in || 1800) * 1000
  }
  saveSession(session)
  return session
}

/**
 * 强制换一张令牌，**不看本地有效期**。并发调用只打一次。
 *
 * 服务端回 401 时本地 expires_at 完全可能还在未来：密钥轮换、家庭重新绑定、
 * 服务端主动吊销都会这样。按有效期判断会返回**同一个** token，重试必然再次 401
 * —— 用户看到的是「怎么点都失败，杀掉小程序重进才好」。
 * 所以 401 这条路径必须绕过 isExpired 直接换票，refresh_token 也废了才回落到重新登录。
 */
function refreshNow() {
  if (!loginPromise) {
    const s = getSession()
    loginPromise = (s && s.refreshToken ? refresh() : login())
      .catch(() => login())
      .finally(() => {
        loginPromise = null
      })
  }
  return loginPromise
}

/** 保证有可用会话；并发调用只登录一次 */
function ensureSession() {
  const s = getSession()
  if (s && !isExpired(s)) return Promise.resolve(s)
  return refreshNow()
}

module.exports = {
  getToken,
  getSession,
  saveSession,
  clearSession,
  ensureSession,
  refreshNow,
  login
}
