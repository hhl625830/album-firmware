/**
 * command.js — 命令下发：把「设为相框当前照片」写成一条设备待执行命令
 *
 * 契约链路（技术方案 §7「设备不接收图片 URL」，开发文档 §4.2 / §4.3）：
 *   1. 小程序 POST /v1/devices/{device_id}/display {asset_id, display_policy, ttl_s}
 *   2. 服务端校验归属 + 绑定 → 写 pending_command → MQTT 发 {command_id, generation}
 *   3. 设备 GET /v1/devices/pending 取任务 → 换 L1 短时效凭证 → 下载 → POST ack
 *
 * 三条边界，前端必须守住：
 *   - **离线不是失败**：命令照样落库，设备上线后自己拉。离线给「等上线」提示，不给「设置失败」。
 *   - **不猜成功**：只有服务端受理（202 且回 command_id）才算成功，本地不留「假装已设置」的乐观态。
 *   - **一次点击一条命令**：重复点同一张不再发，避免 generation 空转把设备刷成幻灯片。
 */
const { API } = require('./constants')
const { get, post } = require('./request')

/** 本期只有一个策略：单张替换当前画面。真正的播放列表是另一条产品线，不预留假字段 */
const DISPLAY_POLICY = 'single'

/**
 * 命令有效期 24h（服务端写入 expires_at，设备侧按此丢弃过期命令）。
 * 取 24h 的理由：设备离线可能持续几天，但隔了三天突然亮出一张「昨天点的」照片是惊吓不是惊喜；
 * 一天之内上线补显示符合预期，超过就当作过期，用户重新点一次成本极低。
 */
const DISPLAY_TTL_S = 24 * 3600

/** 设备摘要缓存 5min：足够让连续几次点击不再打 /households/me，又不会把解绑信息缓存太久 */
const DEVICE_CACHE_MS = 5 * 60 * 1000

let deviceCache = null
let devicePromise = null

function fail(code, message) {
  const e = new Error(message || code)
  e.code = code
  return e
}

/**
 * 设备选择：本期每户一台。多于一台时优先在线那台 —— 用户点「设为当前照片」时
 * 想的是「那台亮着的相框」，而不是数组第一个。
 */
function pickDevice(household) {
  const list = (household && household.devices) || []
  if (list.length === 0) throw fail('NO_DEVICE', '家庭下没有设备')
  const online = list.filter((d) => d && d.online)
  const d = online[0] || list[0]
  return {
    deviceId: d.device_id || '',
    name: d.name || '相框',
    online: !!d.online
  }
}

/** 复用 app.globalData 里首页已拉到的家庭摘要，避免进 chat 页再打一次 */
function householdFromApp() {
  const app = typeof getApp === 'function' ? getApp() : null
  const h = app && app.globalData && app.globalData.household
  return h && h.devices && h.devices.length ? h : null
}

/**
 * 取当前设备（带缓存与并发去重）。
 * force=true 用于收到 DEVICE_NOT_FOUND 后重取一次，避免拿到已被解绑的旧摘要。
 */
function ensureDevice(force) {
  if (!force && deviceCache && Date.now() - deviceCache.at < DEVICE_CACHE_MS) {
    return Promise.resolve(deviceCache.value)
  }
  if (devicePromise) return devicePromise

  const cached = force ? null : householdFromApp()
  devicePromise = (cached ? Promise.resolve(cached) : get(API.householdMe))
    .then((household) => {
      const device = pickDevice(household)
      deviceCache = { at: Date.now(), value: device }
      return device
    })
    .finally(() => {
      devicePromise = null
    })

  return devicePromise
}

function resetCache() {
  deviceCache = null
  devicePromise = null
}

function normalizePush(res, device) {
  const body = res || {}
  if (!body.command_id) {
    // 没有 command_id 就没有可追溯的命令，不能当成功
    throw fail('SERVER', '响应缺少 command_id')
  }
  return {
    commandId: body.command_id,
    generation: typeof body.generation === 'number' ? body.generation : 0,
    accepted: body.accepted !== false,
    // 服务端没回 device_online 时退到本地摘要：两者都可能过期，但比默认 true 更保守
    deviceOnline: typeof body.device_online === 'boolean' ? body.device_online : !!device.online,
    expiresAt: body.expires_at || '',
    duplicate: !!body.duplicate
  }
}

/**
 * 下发「显示这张照片」命令。
 * @param {{assetId: string, turnId?: string}} options
 * @returns {Promise<{commandId:string, generation:number, accepted:boolean,
 *                    deviceOnline:boolean, expiresAt:string, duplicate:boolean}>}
 */
async function pushDisplay(options) {
  const assetId = options && options.assetId
  if (!assetId) throw fail('INVALID_ARGUMENT', '缺少 asset_id')

  const device = await ensureDevice()
  if (!device.deviceId) throw fail('NO_DEVICE', '设备缺少 device_id')

  const body = {
    asset_id: assetId,
    display_policy: DISPLAY_POLICY,
    ttl_s: DISPLAY_TTL_S
  }
  // turn_id 只用于服务端把命令和当轮检索串起来做问题定位，不参与业务判定
  if (options.turnId) body.turn_id = options.turnId

  const res = await post(API.deviceDisplay(device.deviceId), body)
  return normalizePush(res, device)
}

/* ================= 文案映射 ================= */

const TOAST = {
  NO_DEVICE: '还没有绑定相框',
  DEVICE_NOT_FOUND: '相框已被解绑',
  ASSET_NOT_FOUND: '这张照片已不在相册里',
  RATE_LIMITED: '操作太频繁，请稍后重试',
  INVALID_ARGUMENT: '设置失败，请重试',
  AUTH: '登录已失效，请重新进入小程序',
  NETWORK: '网络中断，请重试',
  SERVER: '服务暂时不可用，请稍后再试',
  UNKNOWN: '设置失败，请重试'
}

/** 可重试的码：界面保留按钮，其余（解绑、照片被删）重试只会再失败一次 */
const RETRYABLE = {
  RATE_LIMITED: true,
  NETWORK: true,
  SERVER: true,
  UNKNOWN: true
}

function resolveCode(err) {
  if (!err) return 'UNKNOWN'
  if (err.code && TOAST[err.code]) return err.code
  const s = err.statusCode || 0
  if (s === 401 || s === 403) return 'AUTH'
  if (s === 404) return 'ASSET_NOT_FOUND'
  if (s === 429) return 'RATE_LIMITED'
  if (s >= 500) return 'SERVER'
  if (err.code === 'NETWORK' || s === 0) return 'NETWORK'
  return 'UNKNOWN'
}

/** 统一错误出口：页面只读 { code, toast, retryable }，不自己拼文案 */
function describeError(err) {
  const code = resolveCode(err)
  return {
    code,
    toast: TOAST[code] || TOAST.UNKNOWN,
    retryable: !!RETRYABLE[code]
  }
}

/** 成功提示：在线是「已设置」，离线是「已排队」——同一动作两种事实，不能合成一句 */
function toastFor(res) {
  return res && res.deviceOnline === false
    ? '相框当前离线，联网后会自动显示'
    : '已设为相框当前照片'
}

/** 按钮完成态文案：离线排队时不能写「已设为」，否则用户会以为已经亮了 */
function pushedText(res) {
  return res && res.deviceOnline === false ? '已排队，等相框上线' : '已设为相框当前照片'
}

module.exports = {
  DISPLAY_POLICY,
  DISPLAY_TTL_S,
  ensureDevice,
  pushDisplay,
  describeError,
  toastFor,
  pushedText,
  pickDevice,
  resetCache
}
