/**
 * constants.js — 环境与协议常量
 *
 * 📌 上线前待替换：API_BASE.prod 的真实域名（当前为占位，不可用于生产）
 */

const API_BASE = {
  /** 本地后端；开发者工具需勾选「不校验合法域名」，真机调试见 getApiBase 的覆盖机制 */
  // dev: 'http://127.0.0.1:8000',
  // dev: 'http://127.0.0.1:8000',
  dev: 'http://192.168.1.17:8000',
  /** TODO 替换为真实域名（必须已备案 + 配进公众平台 request 合法域名） */
  prod: 'https://api.example.com'
}

/**
 * 当前环境**由平台告知**，不由人手改。
 *
 * 原来这里是 `const ENV = 'dev'`：上传体验版时忘了改，所有请求打到 127.0.0.1，
 * 手机上表现为整个小程序白屏 —— 而「改完忘了改回来」恰恰是最容易发生的事。
 * 现在按 envVersion 派生：正式版 → prod，开发版/体验版 → dev。
 */
function detectEnv() {
  try {
    const info = wx.getAccountInfoSync()
    const version = info && info.miniProgram && info.miniProgram.envVersion
    return version === 'release' ? 'prod' : 'dev'
  } catch (e) {
    // 老基础库/非小程序环境：按开发环境处理，宁可连不上也不要误连生产
    return 'dev'
  }
}

const ENV = detectEnv()

/** 真机调试用的接口地址覆盖键（见 getApiBase） */
const API_BASE_OVERRIDE_KEY = 'api_base_override'

/**
 * 取接口根地址。**每次调用都重新解析**，不缓存 —— 真机调试改完覆盖地址不该重启才生效。
 *
 * 真机上的 127.0.0.1 指向手机自己，必然连不上，以前要在源码里手改 IP、
 * 改完还得记得改回来。现在用 `wx.setStorageSync('api_base_override', 'http://192.168.x.x:8000')`
 * 即可，不必动源码。
 *
 * 正式版**永不接受本地覆盖**：存储里遗留的一条键就能把线上流量引到别处，
 * 这个口子不能开。
 */
function getApiBase() {
  if (ENV !== 'prod') {
    try {
      const override = wx.getStorageSync(API_BASE_OVERRIDE_KEY)
      if (override && /^https?:\/\//.test(override)) return override.replace(/\/+$/, '')
    } catch (e) {
      /* 存储不可用就用默认值 */
    }
  }
  return API_BASE[ENV]
}

/** 接口路径（与 docs/电子相册开发文档.md §4.2 一一对应） */
const API = {
  login: '/v1/auth/wechat/login',
  refresh: '/v1/auth/refresh',
  householdMe: '/v1/households/me',
  assets: '/v1/assets',
  /**
   * 软删一张照片。服务端同时作废所有指向它的未执行展示命令 ——
   * 否则相框上线后会先拉到那条命令、取图 404，白跑一趟还把屏刷成错误态。
   */
  assetDelete: (id) => `/v1/assets/${id}`,
  uploadTickets: '/v1/uploads/tickets',
  assetConfirm: (id) => `/v1/assets/${id}/confirm`,
  dialogQuery: '/v1/dialog/query',
  /**
   * 下发「当前展示哪张」（小程序 → 云）。202 受理，命令落 pending_command，
   * 再由 MQTT 通知设备拉 /v1/devices/pending —— 两个端点一个写一个读，不要混用。
   */
  deviceDisplay: (deviceId) => `/v1/devices/${deviceId}/display`,
  /** 家庭会话发起，生成一次性 6 位码（TTL 600s）供相框输入（小程序出码 / 相框输码） */
  deviceClaimCode: '/v1/devices/claim-code',
  /**
   * 解除绑定。服务端置 unbound_at 并清 secret_hash；
   * 相框下次拉 pending 得到 404，据此清掉本地准入窗口与缓存归属（设备侧自清理）。
   */
  deviceUnbind: (deviceId) => `/v1/devices/${deviceId}/unbind`,
  /** 设备侧拉取/ack（Device token 鉴权），小程序不调用，仅留作契约索引 */
  devicePending: '/v1/devices/pending',
  deviceAck: (commandId) => `/v1/devices/pending/${commandId}/ack`
}

/** 业务错误码 → 中文文案（开发文档 §6.2 一一对应，禁止合并） */
const UPLOAD_ERROR_TEXT = {
  HEIC_DECODE_FAIL: '这张 HEIC 格式无法转换',
  EXIF_INVALID: '照片信息损坏，无法读取',
  TOO_LARGE: '照片超过 30MB',
  UPLOAD_TIMEOUT: '上传超时',
  NETWORK: '网络中断',
  /*
   * 第 6 类：服务端故障（5xx / 票面异常 / 缺 ETag）。
   * 契约里的 5 类都是「用户可理解、可自行处理」的原因，服务端故障不属于其中任何一类。
   * 把它伪装成「网络中断」会让用户反复切网重试，所以单列，但同样可重试。
   * ⚠️ 设计稿 upload-v1.0.md §5 需补录此状态文案。
   */
  SERVER: '服务暂时不可用，请稍后再试',
  /*
   * 第 7 类：本地文件已失效（纯前端态，不来自服务端契约，也绝不上报）。
   * 触发场景：上次没传完，重进页面时系统已回收小程序临时文件 —— 三层派生图没了，
   * 既没法续传也没法重传，只能请用户重新选图。
   * 不给它一个明确文案，用户只会看到一张照片凭空消失。
   */
  SOURCE_LOST: '原图已失效，请重新选择'
}

/** 不可重试的错误码：界面给「移除」而非「重试」 */
const UPLOAD_ERROR_RETRYABLE = {
  HEIC_DECODE_FAIL: false,
  EXIF_INVALID: false,
  TOO_LARGE: false,
  UPLOAD_TIMEOUT: true,
  NETWORK: true,
  SERVER: true,
  // 本地文件已经没了，重试只会再失败一次
  SOURCE_LOST: false
}

/** 单张原始图上限 30MB，三层派生图合计上限 2MB（开发文档 §6.2） */
const LIMITS = {
  ORIGIN_MAX_BYTES: 30 * 1024 * 1024,
  DERIVED_MAX_BYTES: 2 * 1024 * 1024,
  CONCURRENT_UPLOAD: 3
}

/**
 * 三层派生图规格（开发文档 §6.2 + 技术方案 §149）
 *
 * L0：索引源。保原始比例，长边不超过 1024 且**不放大**（插值不增加信息，只增体积，
 *     还会让 content_sha256 依赖插值实现）。
 * L1：相框展示图。必须精确 800×480，设备端零二次缩放；比例 5:3，因此从 L0 **中心裁切**。
 * L2：结果列表缩略图。比例同 L1，0.4 倍。
 *
 * 三档统一压成 JPEG，重编码本身就是剥离 GPS / 设备标识 / 拍摄参数的唯一可靠手段。
 */
const LAYERS = {
  L0: { maxLongSide: 1024 },
  L1: { width: 800, height: 480 },
  L2: { width: 320, height: 192 }
}

/** JPEG 质量阶梯：三层合计超过 2MB 时逐级下调重编 */
const JPEG_QUALITY_LADDER = [0.82, 0.72, 0.62, 0.5]

module.exports = {
  ENV,
  API_BASE,
  getApiBase,
  API_BASE_OVERRIDE_KEY,
  API,
  UPLOAD_ERROR_TEXT,
  UPLOAD_ERROR_RETRYABLE,
  LIMITS,
  LAYERS,
  JPEG_QUALITY_LADDER
}
