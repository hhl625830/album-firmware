/**
 * command 模块断言（命令下发）
 *
 * 这是「设为相框当前照片」的唯一写路径，四个判断错了任何一个，症状都是
 * 「点了没反应」或者「相框莫名亮起一张没点过的图」，而日志里什么都看不出来：
 *   - 成功判据是**拿到 command_id**，不是 HTTP 2xx；
 *   - 离线是**受理成功**，不是失败；
 *   - `device_online` 缺失时退到本地摘要，不能默认 true；
 *   - 设备摘要缓存 5min + 并发去重，否则连点会打爆 /households/me。
 *
 * 这里跑的是真实 command.js + 真实 request.js，只 mock 最底层的 `wx`。
 *
 * 跑法：node test/test-command.js
 */
const path = require('path')
const { makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const ROOT = path.join(__dirname, '..')
const { chk, exit } = makeAsserter()

/* ------------------------------------------------------------------ 底层 wx */

let requests = []
let responder = null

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
  getStorageSync: () => '',
  setStorageSync: () => {},
  removeStorageSync: () => {},
  login: (o) => o.success({ code: 'code_x' })
}

const command = require(ROOT + '/utils/command')
const { API } = require(ROOT + '/utils/constants')

/** 默认应答：设备摘要 + 合法 display 响应 */
function reset(opts = {}) {
  command.resetCache()
  requests = []
  responder = (o) => {
    if (o.url.endsWith(API.householdMe)) {
      return { statusCode: 200, data: opts.household || { devices: [DEFAULT_DEVICE] } }
    }
    if (o.url.includes('/display')) {
      return { statusCode: 202, data: opts.display !== undefined ? opts.display : { command_id: 'cmd_1', generation: 1, accepted: true, device_online: true, expires_at: '2026-11-18T00:00:00Z' } }
    }
    return { statusCode: 404, data: { code: 'NOT_FOUND' } }
  }
}

const DEFAULT_DEVICE = { device_id: 'dev_1', name: '客厅相框', online: true }

;(async () => {
  /* ============ 1. 设备选择 ============ */
  reset()
  let err = null
  try {
    command.pickDevice({ devices: [] })
  } catch (e) {
    err = e
  }
  chk('1.1 没有设备时报 NO_DEVICE（不是静默失败）', err && err.code, 'NO_DEVICE')

  const online = command.pickDevice({
    devices: [
      { device_id: 'dev_off', name: '卧室', online: false },
      { device_id: 'dev_on', name: '客厅', online: true }
    ]
  })
  chk('1.2 多台时优先在线那台（用户想的是「亮着的那台」）', online.deviceId, 'dev_on')
  chk('1.3 带上名字与在线态', online.name + '/' + online.online, '客厅/true')

  const allOff = command.pickDevice({
    devices: [
      { device_id: 'dev_a', name: 'A', online: false },
      { device_id: 'dev_b', name: 'B', online: false }
    ]
  })
  chk('1.4 全离线性取第一台（不报错，命令照样落库）', allOff.deviceId, 'dev_a')

  /* ============ 2. 请求形状 ============ */
  reset()
  let res = await command.pushDisplay({ assetId: 'a1' })
  const displayReq = requests.find((r) => r.url.includes('/display'))
  chk('2.1 路径是 /v1/devices/{id}/display', displayReq.url.endsWith('/v1/devices/dev_1/display'), true)
  chk('2.2 用 POST', displayReq.method, 'POST')
  chk('2.3 带 asset_id', displayReq.data.asset_id, 'a1')
  chk('2.4 策略固定 single（本期只有这一种）', displayReq.data.display_policy, 'single')
  chk('2.5 TTL 取 24h', displayReq.data.ttl_s, command.DISPLAY_TTL_S)
  chk('2.6 没有 turnId 就不带 turn_id（不发空字段）', 'turn_id' in displayReq.data, false)
  chk('2.7 请求头带幂等键（重放不会刷 generation）', !!displayReq.header['Idempotency-Key'], true)
  chk('2.8 缺 assetId 直接拒绝', await command.pushDisplay({}).then(() => 'no-throw', (e) => e.code), 'INVALID_ARGUMENT')

  reset()
  await command.pushDisplay({ assetId: 'a1', turnId: 'turn_9' })
  chk('2.9 有 turnId 才带（只用于排障串链路）', requests.find((r) => r.url.includes('/display')).data.turn_id, 'turn_9')

  /* ============ 3. 成功判据 ============ */
  reset()
  chk('3.1 202 + command_id → 成功', res.commandId, 'cmd_1')
  chk('3.2 透出 generation', res.generation, 1)

  reset({ display: { generation: 1, accepted: true } })
  chk(
    '3.3 没有 command_id 就是失败（没有 ID 就没有可追溯、可 ack 的命令）',
    await command.pushDisplay({ assetId: 'a1' }).then(() => 'no-throw', (e) => e.code),
    'SERVER'
  )

  /* ============ 4. 离线语义 ============ */
  reset({ display: { command_id: 'cmd_2', generation: 2, device_online: false } })
  res = await command.pushDisplay({ assetId: 'a1' })
  chk('4.1 离线仍算受理成功', res.accepted, true)
  chk('4.2 透出离线态', res.deviceOnline, false)
  chk('4.3 离线按钮文案是「已排队」不是「已设为」', command.pushedText(res), '已排队，等相框上线')
  chk('4.4 离线 toast 要说清楚会自动补显示', command.toastFor(res), '相框当前离线，联网后会自动显示')

  // 服务端没回 device_online → 退到本地摘要（这里是离线），不能默认 true
  reset({
    household: { devices: [{ device_id: 'dev_1', name: '客厅相框', online: false }] },
    display: { command_id: 'cmd_3', generation: 3 }
  })
  res = await command.pushDisplay({ assetId: 'a1' })
  chk('4.5 缺 device_online 时退到本地摘要，不谎称已设置', res.deviceOnline, false)
  chk('4.6 文案随之走离线分支', command.toastFor(res), '相框当前离线，联网后会自动显示')

  reset({ household: { devices: [{ device_id: 'dev_1', online: true }] }, display: { command_id: 'cmd_4', generation: 4 } })
  chk('4.7 本地摘要在线的同样退对了', (await command.pushDisplay({ assetId: 'a1' })).deviceOnline, true)

  /* ============ 5. 设备摘要缓存与并发 ============ */
  reset()
  await command.ensureDevice()
  await command.ensureDevice()
  chk('5.1 5min 内只取一次摘要', requests.filter((r) => r.url.endsWith(API.householdMe)).length, 1)

  reset()
  await Promise.all([command.ensureDevice(), command.ensureDevice(), command.ensureDevice()])
  chk('5.2 并发调用只发一次（inflight 共享）', requests.filter((r) => r.url.endsWith(API.householdMe)).length, 1)

  requests = []
  await command.ensureDevice(true)
  chk('5.3 force 时重新取（收到 DEVICE_NOT_FOUND 后要用）', requests.filter((r) => r.url.endsWith(API.householdMe)).length, 1)

  reset()
  await command.ensureDevice()
  command.resetCache()
  await command.ensureDevice()
  chk('5.4 resetCache 后必须重新取（否则一直用已解绑的 device_id）', requests.filter((r) => r.url.endsWith(API.householdMe)).length, 2)

  /* ============ 6. 复用首页已拉到的摘要 ============ */
  reset()
  globalThis.getApp = () => ({ globalData: { household: { devices: [{ device_id: 'dev_app', online: true }] } } })
  const fromApp = await command.ensureDevice()
  chk('6.1 首页已拉过就直接复用，不再打接口', requests.length, 0)
  chk('6.2 用的是首页那份', fromApp.deviceId, 'dev_app')
  delete globalThis.getApp
  command.resetCache()

  /* ============ 7. 错误映射 ============ */
  const cases = [
    [{ statusCode: 401, data: {} }, 'AUTH', '登录已失效，请重新进入小程序'],
    [{ statusCode: 403, data: {} }, 'AUTH', '登录已失效，请重新进入小程序'],
    [{ statusCode: 404, data: { code: 'ASSET_NOT_FOUND' } }, 'ASSET_NOT_FOUND', '这张照片已不在相册里'],
    [{ statusCode: 429, data: {} }, 'RATE_LIMITED', '操作太频繁，请稍后重试'],
    [{ statusCode: 500, data: {} }, 'SERVER', '服务暂时不可用，请稍后再试'],
    [{ statusCode: 503, data: {} }, 'SERVER', '服务暂时不可用，请稍后再试']
  ]
  cases.forEach(([raw, code, toast], i) => {
    const d = command.describeError(Object.assign(new Error('x'), raw))
    chk(`7.${i + 1} ${raw.statusCode} → ${code}`, d.code + '|' + d.toast, code + '|' + toast)
  })

  const netErr = Object.assign(new Error('net'), { code: 'NETWORK', statusCode: 0 })
  chk('7.N1 网络中断单独一类（用户该做的是检查网络）', command.describeError(netErr).code, 'NETWORK')
  chk('7.N2 网络可重试', command.describeError(netErr).retryable, true)
  chk('7.N3 照片被删不可重试（重点一次还是失败）', command.describeError({ code: 'ASSET_NOT_FOUND' }).retryable, false)
  chk('7.N4 未知错误有兜底文案', command.describeError({ statusCode: 418 }).toast, '设置失败，请重试')

  /* ============ 8. HTTP 层失败要冒泡出来 ============ */
  reset()
  responder = (o) => {
    if (o.url.endsWith(API.householdMe)) return { statusCode: 200, data: { devices: [DEFAULT_DEVICE] } }
    return { statusCode: 404, data: { code: 'DEVICE_NOT_FOUND', message: '设备不存在或已解绑' } }
  }
  const httpErr = await command.pushDisplay({ assetId: 'a1' }).then(() => null, (e) => e)
  chk('8.1 404 抛出而不是当成功', httpErr.statusCode, 404)
  chk('8.2 错误码透传给页面（页面据此清缓存）', command.describeError(httpErr).code, 'DEVICE_NOT_FOUND')

  exit()
})()
