/**
 * 网络层与环境派生断言（request.js / auth.js / constants.js）
 *
 * 这里验的是「线上才会出事、本地永远绿」的那几条：
 *   1. 环境由平台告知，不由人手改 —— 忘改一次就是整站白屏；
 *   2. 401 必须强制换票，不能因为「本地有效期还没到」就原样重试；
 *   3. 重试只发生一次，401 死循环比报错更难查；
 *   4. household_id 出现在请求体里直接拒绝（前端的另一半保险）。
 *
 * 跑的是真实 constants/auth/request，只 mock `wx`。
 *
 * 跑法：node test/test-request.js
 */
const path = require('path')
const { makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const ROOT = path.join(__dirname, '..')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 底层 wx */

let requests = []
let responder = null
let storage = {}
let envVersion = 'develop'
let loginCalls = 0

globalThis.wx = {
  request: (o) => {
    requests.push({ url: o.url, method: o.method, data: o.data, header: o.header })
    const res = responder(o)
    if (res === 'fail') {
      o.fail({ errMsg: 'request:fail' })
      return
    }
    o.success(res)
  },
  getStorageSync: (k) => storage[k] || '',
  setStorageSync: (k, v) => {
    storage[k] = v
  },
  removeStorageSync: (k) => {
    delete storage[k]
  },
  login: (o) => {
    loginCalls += 1
    o.success({ code: 'code_' + loginCalls })
  },
  getAccountInfoSync: () => ({ miniProgram: { envVersion: envVersion } })
}

/**
 * 重新装载模块。
 * constants 在模块顶层就把 ENV 算成常量，改 envVersion 后必须清缓存重载，
 * 否则测的永远是第一次装载时的那个环境。
 */
function fresh(version) {
  envVersion = version || 'develop'
  ;['./constants', './auth', './request'].forEach((m) => {
    delete require.cache[require.resolve(path.join(ROOT, 'utils', m))]
  })
  const constants = require(path.join(ROOT, 'utils/constants'))
  const auth = require(path.join(ROOT, 'utils/auth'))
  const request = require(path.join(ROOT, 'utils/request'))
  return { constants, auth, request }
}

function reset() {
  requests = []
  storage = {}
  loginCalls = 0
  responder = () => ({ statusCode: 200, data: {} })
}

;(async () => {
  /* ============ 1. 环境派生 ============ */
  reset()
  let m = fresh('develop')
  chk('1.1 开发版走本地后端', m.constants.ENV, 'dev')
  chk('1.2 开发版根地址取 dev', m.constants.getApiBase(), m.constants.API_BASE.dev)

  m = fresh('trial')
  chk('1.3 体验版同样走 dev（不误连生产）', m.constants.ENV, 'dev')

  m = fresh('release')
  chk('1.4 正式版自动切 prod（不需要人记得改）', m.constants.ENV, 'prod')
  chk('1.5 正式版根地址取 prod', m.constants.getApiBase(), m.constants.API_BASE.prod)

  /* ============ 2. 真机调试的地址覆盖 ============ */
  m = fresh('develop')
  storage.api_base_override = 'http://192.168.1.7:8000'
  chk('2.1 非正式版接受本地覆盖（真机不必改源码）', m.constants.getApiBase(), 'http://192.168.1.7:8000')

  storage.api_base_override = 'http://192.168.1.7:8000///'
  chk('2.2 覆盖地址去掉尾部斜杠（否则拼出双斜杠路径）', m.constants.getApiBase(), 'http://192.168.1.7:8000')

  storage.api_base_override = 'file:///etc/passwd'
  chk('2.3 非 http(s) 的覆盖值不采纳', m.constants.getApiBase(), m.constants.API_BASE.dev)

  m = fresh('release')
  storage.api_base_override = 'http://evil.example.com'
  chk('2.4 正式版绝不接受覆盖（存储里一条遗留键不能改流量的去向）', m.constants.getApiBase(), m.constants.API_BASE.prod)

  /* ============ 3. 401 强制换票 ============ */
  reset()
  m = fresh('develop')
  // 本地会话「看着还很新鲜」：这正是线上吊销/密钥轮换时的真实样子
  m.auth.saveSession({
    token: 'old.token',
    refreshToken: 'rt_1',
    expires_at: Date.now() + 25 * 60 * 1000
  })

  // 第一次业务请求 401，换票后的重试才放行 —— 这才是「续期救回来」的真实形状
  let assetHits = 0
  responder = (o) => {
    if (o.url.endsWith('/v1/assets')) {
      assetHits += 1
      return assetHits === 1 ? { statusCode: 401, data: { code: 'AUTH' } } : { statusCode: 200, data: { items: [] } }
    }
    if (o.url.endsWith('/v1/auth/refresh')) {
      return { statusCode: 200, data: { token: 'new.token', refresh_token: 'rt_2', expires_in: 1800 } }
    }
    return { statusCode: 200, data: {} }
  }

  const res = await m.request.get('/v1/assets')
  const authed = requests.filter((r) => r.url.endsWith('/v1/assets'))
  chk('3.1 401 后业务请求成功（不是把 401 抛给页面）', !!res, true)
  chk('3.2 真的换了一次票', requests.some((r) => r.url.endsWith('/v1/auth/refresh')), true)
  chk('3.3 重试用的是新令牌，不是同一张', authed[1].header.Authorization, 'Bearer new.token')
  chk('3.4 业务请求总共两次（一次原始 + 一次重试）', authed.length, 2)

  /* ============ 4. 重试只一次 ============ */
  reset()
  m = fresh('develop')
  m.auth.saveSession({ token: 'bad.token', refreshToken: 'rt', expires_at: Date.now() + 60000 })
  responder = (o) => {
    if (o.url.endsWith('/v1/auth/refresh')) {
      return { statusCode: 200, data: { token: 'still.bad', refresh_token: 'rt', expires_in: 1800 } }
    }
    return { statusCode: 401, data: { code: 'AUTH' } }
  }

  const err = await m.request.get('/v1/assets').then(
    () => null,
    (e) => e
  )
  chk('4.1 换票后仍 401 就如实报错', err && err.statusCode, 401)
  chk('4.2 不无限重试（业务请求恰好两次）', requests.filter((r) => r.url.endsWith('/v1/assets')).length, 2)

  /* ============ 5. 请求体禁传 household_id ============ */
  reset()
  m = fresh('develop')
  const banned = await m.request
    .post('/v1/assets', { household_id: 'hh_1' })
    .then(
      () => null,
      (e) => e
    )
  chk('5.1 顶层 household_id 直接拒绝', !!banned && /household_id/.test(banned.message), true)
  chk('5.2 拒绝发生在发请求之前（服务端一行都没收到）', requests.length, 0)

  const nested = await m.request
    .post('/v1/devices/x/display', { asset_id: 'a1', extra: { householdId: 'hh_1' } })
    .then(
      () => null,
      (e) => e
    )
  chk('5.3 嵌套层级里的驼峰变体同样拒绝', !!nested && /household_id/.test(nested.message), true)

  /* ============ 6. 正常请求不被误伤 ============ */
  reset()
  m = fresh('develop')
  m.auth.saveSession({ token: 'tk', refreshToken: 'rt', expires_at: Date.now() + 600000 })
  responder = () => ({ statusCode: 200, data: { ok: true } })
  const fine = await m.request.post('/v1/devices/x/display', { asset_id: 'a1', ttl_s: 86400 })
  chk('6.1 正常请求体不被拦', fine.ok, true)
  chk('6.2 写请求带幂等键（重放才能返回首次结果）', !!requests[0].header['Idempotency-Key'], true)

  const got = await m.request.get('/v1/assets', { limit: 6 })
  chk('6.3 GET 不带幂等键（只读请求没有重放语义）', requests[1].header['Idempotency-Key'], undefined)
  chk('6.4 GET 仍带 Authorization', requests[1].header.Authorization.indexOf('Bearer ') === 0, true)
  chk('6.5 返回体原样给出', got !== null && got !== undefined, true)

  exit()
})()
