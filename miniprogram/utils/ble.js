/**
 * ble.js — 相框蓝牙直连（配网 + 配对的手机侧通道）
 *
 * 为什么要有这一层：wx.* 的蓝牙 API 全是「成功/失败回调 + 全局事件」的形态，
 * 页面里直接用它，一个配网流程要嵌五层回调，还会把「连接状态」这件事散在四个地方。
 * 这里收敛成：
 *   - 一次性动作（开适配器、搜索、连接、读特征、写特征）→ Promise；
 *   - 持续事件（发现设备、收到通知、连接断开）→ 显式回调注册，页面自己在 onUnload 里撤。
 *
 * 三条与相框固件对齐的硬约束（见 firmware/components/app_ble/app_ble.h）：
 *   1. 凭据写入格式是 `[总长 u8]SSID\0PASSWORD`，**首片的第 0 字节是总长**，
 *      固件靠它判断收齐没有。少写这个字节，固件永远等不完，表现为「写完没反应」。
 *   2. 写入必须**逐片串行**（等上一个 write 的回调再写下一个）。并发写会让 ATT 队列
 *      乱序，固件侧拼出来的 SSID 是错的字节序 —— 而它只会报 BAD_CRED，看不出是乱序。
 *   3. 相框的 ATT MTU 上限是 64（为省内部 RAM 硬压下来的），单包有效载荷 = MTU-3。
 *      不能按默认 20 字节切：那会把一条 40 字节的凭据拆成三片，多两次往返。
 */

/** 与 app_ble.h 中 APP_BLE_*_UUID 逐字对应，改一边必须改另一边 */
const SVC_UUID = '9F7D0020-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_INFO = '9F7D0021-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_CRED = '9F7D0022-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_STATUS = '9F7D0023-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_PAIR = '9F7D0024-3D5A-4F6B-9F8D-8B6F3A2C0001'

/** 固件声明的 stage，见 app_ble_stage_t */
const STAGE = {
  IDLE: 0,
  CRED_OK: 1,
  NET_UP: 2,
  BOUND: 3
}

/** 固件声明的 code，见 app_ble_code_t */
const CODE = {
  OK: 0,
  BAD_CRED: 1,
  CLAIM_FAILED: 2,
  PENDING: 3
}

/** 广播名前缀：固件用 prov_ap_ssid(net_sn()) 派生，与 SoftAP 热点同名 */
const NAME_PREFIX = '相册-'

/** 未协商成功时的保守包长：ATT 默认 MTU 23 - 3 字节头 */
const DEFAULT_CHUNK = 20
/** 相框固件 ATT_PREFERRED_MTU=64，协商成功后的包长 */
const PREFERRED_MTU = 64

/* ------------------------------------------------------------------ 基础封装 */

function call(fn, options) {
  return new Promise((resolve, reject) => {
    fn(
      Object.assign({}, options, {
        success: resolve,
        fail: (err) => reject(normalize(err))
      })
    )
  })
}

/**
 * 把 wx 的蓝牙错误码翻成可读原因。
 *
 * 不做这层，用户在「没开蓝牙」和「没给定位权限」两种情况下看到的都是
 * `errCode:10000`，而这两种的解法完全不同（一个去开开关，一个去开权限）。
 */
function normalize(err) {
  const code = err && err.errCode
  const map = {
    10000: '蓝牙未开启，请到系统设置里打开蓝牙',
    10001: '请允许小程序使用蓝牙',
    10002: '没有找到指定设备',
    10003: '连接失败，请靠近相框再试',
    10004: '没有找到指定服务，可能固件版本不匹配',
    10005: '没有找到指定特征值，可能固件版本不匹配',
    10006: '连接已断开',
    10007: '该特征值不支持此操作',
    10008: '系统异常，请重试',
    10009: '系统版本过低，不支持蓝牙',
    10012: '连接超时，请靠近相框再试',
    10013: '设备 ID 无效'
  }
  const e = new Error((err && (map[code] || err.errMsg)) || '蓝牙操作失败')
  e.errCode = code
  e.raw = err
  return e
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms))

/* ------------------------------------------------------------------ 广播解析 */

/**
 * 从广播里认出"这是我们家的相框"。
 *
 * 判据是**服务 UUID**而不是名字前缀：名字可能被别的设备占用，而 128 位 UUID 是
 * 我们自己的。名字只用来给人看（列表里显示「相册-586C」比一串 UUID 友好）。
 *
 * 为什么还要看 advertisServiceUUIDs 之外的分支：iOS 的广播包只装得下 31 字节，
 * 128 位 UUID 正好占满，于是名字只能塞进扫描响应 —— 有的机型在
 * localName 和 advertisServiceUUIDs 里各给一半，两边都要认。
 */
function parseDevice(dev) {
  const rawName = dev.name || dev.localName || ''
  const uuids = (dev.advertisServiceUUIDs || []).map((u) => String(u).toUpperCase())
  const byUuid = uuids.indexOf(SVC_UUID) >= 0
  const byName = rawName.indexOf(NAME_PREFIX) === 0
  if (!byUuid && !byName) return null

  // 没名字的设备（iOS 有时只在扫描响应里给名字）列表里也不能是空白行 ——
  // 一行什么都没有，用户没法判断该点哪个
  const name = rawName || '相框'

  return {
    deviceId: dev.deviceId,
    name,
    /** 屏幕/列表上只显示 SN 末四位，太长会折行 */
    shortName: rawName.replace(NAME_PREFIX, '') || name,
    rssi: typeof dev.RSSI === 'number' ? dev.RSSI : -127
  }
}

/** RSSI 排序：信号强的排前面。列表要稳定，同 RSSI 时按 deviceId 兜底 */
function sortDevices(list) {
  return list.slice().sort((a, b) => (b.rssi - a.rssi) || (a.deviceId < b.deviceId ? -1 : 1))
}

/* ------------------------------------------------------------------ 会话对象 */

/**
 * 创建一个 BLE 会话。页面持有一个实例，onUnload 时 close()。
 *
 * 刻意不做成模块级单例：单例会跨页面泄漏监听（第二次进配网页会收到两份
 * onBluetoothDeviceFound，设备列表里出现重复项），而页面生命周期才是最自然的边界。
 */
function createSession() {
  let adapterReady = false
  let connectedId = ''
  let chunkSize = DEFAULT_CHUNK
  let foundCb = null
  let statusCb = null
  let lostCb = null

  const onFound = (res) => {
    if (!foundCb) return
    const list = (res && res.devices) || []
    for (let i = 0; i < list.length; i++) {
      const d = parseDevice(list[i])
      if (d) foundCb(d)
    }
  }

  const onConnectionLost = (res) => {
    // 内部把连接状态清掉：否则页面会以为"还连着"，后续写特征全部报 10006
    if (connectedId && (!res || res.deviceId === connectedId)) {
      connectedId = ''
      if (lostCb) lostCb(res)
    }
  }

  async function openAdapter() {
    if (adapterReady) return
    await call(wx.openBluetoothAdapter)
    adapterReady = true
    wx.onBluetoothDeviceFound(onFound)
    wx.onBLEConnectionStateChange(onConnectionLost)
  }

  /** 开始搜索。services 里给 UUID 能显著减少周边无关设备的回调噪声 */
  async function startScan(onFoundDevice, onError) {
    await openAdapter()
    foundCb = onFoundDevice
    // 先停一次：上一次搜索没停干净时，startBluetoothDevicesDiscovery 会返回 already discovering
    await call(wx.stopBluetoothDevicesDiscovery).catch(() => {})
    await call(wx.startBluetoothDevicesDiscovery, {
      services: [SVC_UUID],
      allowDuplicatesKey: true,
      interval: 0
    })
    if (onError) wx.onBluetoothAdapterStateChange(onError)
  }

  async function stopScan() {
    foundCb = null
    await call(wx.stopBluetoothDevicesDiscovery).catch(() => {})
  }

  async function connect(deviceId) {
    await call(wx.createBLEConnection, { deviceId, timeout: 12000 })
    connectedId = deviceId

    // MTU 协商是**尽力而为**：协商失败不代表连不上，退回 20 字节照样能写，
    // 只是多几个往返。所以这里不能因为 setBLEMTU 失败就判整次连接失败。
    try {
      const res = await call(wx.setBLEMTU, { deviceId, mtu: PREFERRED_MTU })
      const mtu = (res && res.mtu) || PREFERRED_MTU
      chunkSize = Math.max(DEFAULT_CHUNK, mtu - 3)
    } catch (e) {
      chunkSize = DEFAULT_CHUNK
    }
    return chunkSize
  }

  /** 确认服务与四个特征都在。少一个就直接失败，别等到写的时候才报 10005 */
  async function discover() {
    const svc = await call(wx.getBLEDeviceServices, { deviceId: connectedId })
    const hit = (svc.services || []).some((s) => String(s.uuid).toUpperCase() === SVC_UUID)
    if (!hit) throw normalize({ errCode: 10004 })

    const chr = await call(wx.getBLEDeviceCharacteristics, {
      deviceId: connectedId,
      serviceId: SVC_UUID
    })
    const have = {}
    ;(chr.characteristics || []).forEach((c) => {
      have[String(c.uuid).toUpperCase()] = true
    })
    const need = [CH_INFO, CH_CRED, CH_STATUS, CH_PAIR]
    for (let i = 0; i < need.length; i++) {
      if (!have[need[i]]) throw normalize({ errCode: 10005 })
    }
  }

  /**
   * 读 INFO。
   *
   * 顺序很关键：**先挂监听，再发读请求**。反过来做，相框快到在 read 的 success
   * 回调之前就把值回了，监听还没挂上，那一帧就永久丢失 —— 表现为"读了但没数据，
   * 3 秒后超时"，而设备侧完全正常，日志里什么都看不见。
   */
  async function readInfo() {
    const waiter = waitValue(CH_INFO, 3000)
    // 读请求本身出错时不在这里抛：少一次 read 只是没数据，交给 waiter 统一超时，
    // 免得同一次失败产生两条错误路径
    await call(wx.readBLECharacteristicValue, {
      deviceId: connectedId,
      serviceId: SVC_UUID,
      characteristicId: CH_INFO
    }).catch(() => {})
    return waiter
  }

  /** 等某个特征的一次通知/读回。超时抛错，绝不 resolve undefined */
  function waitValue(characteristicId, timeoutMs) {
    return new Promise((resolve, reject) => {
      const target = String(characteristicId).toUpperCase()

      const handler = (res) => {
        if (!res || String(res.characteristicId).toUpperCase() !== target) return
        if (res.deviceId !== connectedId) return
        wx.offBLECharacteristicValueChange(handler)
        clearTimeout(timer)
        resolve(toBuffer(res.value))
      }

      const timer = setTimeout(() => {
        wx.offBLECharacteristicValueChange(handler)
        reject(new Error('相框没有响应，请靠近一点再试'))
      }, timeoutMs)

      wx.onBLECharacteristicValueChange(handler)
    })
  }

  function toBuffer(v) {
    if (!v) return new ArrayBuffer(0)
    return v instanceof ArrayBuffer ? v : new Uint8Array(v).buffer
  }

  /** 订阅 STATUS 通知。返回取消订阅函数 */
  async function subscribeStatus(cb) {
    await call(wx.notifyBLECharacteristicValueChange, {
      deviceId: connectedId,
      serviceId: SVC_UUID,
      characteristicId: CH_STATUS,
      state: true
    })

    statusCb = (res) => {
      if (!res || String(res.characteristicId).toUpperCase() !== CH_STATUS) return
      if (res.deviceId !== connectedId) return
      const b = new Uint8Array(toBuffer(res.value))
      if (b.length < 2) return
      cb({ stage: b[0], code: b[1] })
    }
    wx.onBLECharacteristicValueChange(statusCb)

    return () => {
      if (statusCb) {
        wx.offBLECharacteristicValueChange(statusCb)
        statusCb = null
      }
    }
  }

  /**
   * 分片写。逐片 await —— 见文件头第 2 条：并发写会乱序。
   * writeType 用 'write'（有响应）而不是 'writeNoResponse'：固件侧对每个特征都在
   * 拼接/校验，需要背压；无响应写在 MTU 边缘容易丢片，而丢片的表现是"看起来写成功了
   * 但设备没反应"，比报错难查得多。
   */
  async function writeChunks(characteristicId, bytes) {
    const buf = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes)
    for (let off = 0; off < buf.length; off += chunkSize) {
      const slice = buf.subarray(off, Math.min(off + chunkSize, buf.length))
      await call(wx.writeBLECharacteristicValue, {
        deviceId: connectedId,
        serviceId: SVC_UUID,
        characteristicId,
        value: slice.buffer.slice(slice.byteOffset, slice.byteOffset + slice.byteLength),
        writeType: 'write'
      })
    }
  }

  /**
   * 字符串 → UTF-8 字节。
   *
   * **不能**用 `charCodeAt(i) & 0xff`：那只对 Latin-1 成立，中文会被截成乱码。
   * 而「家里的WiFi」「卧室-5G」这类带中文的 SSID 在国内是常态，截断之后表现为
   * 相框日志里 cred ssid_len 看着对、连网永远失败，且密码那部分也跟着错位。
   * 相框侧 net_apply_wifi() 拿到的就是这串原始字节，ESP-IDF 的 SSID 也是字节数组，
   * 不做任何转码 —— 所以这里必须和手机系统给 SSID 的编码（UTF-8）一致。
   */
  function encodeUtf8(str) {
    const out = []
    for (let i = 0; i < str.length; i++) {
      let cp = str.charCodeAt(i)
      // 代理对（emoji / 生僻字）：合并成真正的码点再编码
      if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < str.length) {
        const lo = str.charCodeAt(i + 1)
        if (lo >= 0xdc00 && lo <= 0xdfff) {
          cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00)
          i++
        }
      }
      if (cp < 0x80) {
        out.push(cp)
      } else if (cp < 0x800) {
        out.push(0xc0 | (cp >> 6), 0x80 | (cp & 0x3f))
      } else if (cp < 0x10000) {
        out.push(0xe0 | (cp >> 12), 0x80 | ((cp >> 6) & 0x3f), 0x80 | (cp & 0x3f))
      } else {
        out.push(
          0xf0 | (cp >> 18),
          0x80 | ((cp >> 12) & 0x3f),
          0x80 | ((cp >> 6) & 0x3f),
          0x80 | (cp & 0x3f)
        )
      }
    }
    return out
  }

  /**
   * 下发 Wi-Fi。payload = [总长 u8]SSID \0 PASSWORD。
   * 注意总长**不含**它自己那个字节（固件先吃掉首字节，再按 need 收后续字节），
   * 且总长按**字节**算，不是按字符数 —— 中文 SSID 一个字 3 字节。
   */
  async function writeCredentials(ssid, psk) {
    const s = String(ssid || '')
    const p = String(psk || '')
    if (!s) throw new Error('Wi-Fi 名称不能为空')

    const body = encodeUtf8(s)
    body.push(0)
    const pskBytes = encodeUtf8(p)
    for (let i = 0; i < pskBytes.length; i++) body.push(pskBytes[i])

    if (body.length + 1 > 255) throw new Error('Wi-Fi 名称或密码过长')

    const payload = new Uint8Array(body.length + 1)
    payload[0] = body.length
    payload.set(body, 1)
    await writeChunks(CH_CRED, payload)
  }

  /** 下发 6 位配对码（ASCII 数字，不带 NUL） */
  async function writePairCode(code) {
    const c = String(code || '')
    if (!/^\d{6}$/.test(c)) throw new Error('配对码必须是 6 位数字')
    const bytes = new Uint8Array(6)
    for (let i = 0; i < 6; i++) bytes[i] = c.charCodeAt(i)
    await writeChunks(CH_PAIR, bytes)
  }

  function onDisconnect(cb) {
    lostCb = cb
  }

  async function close() {
    await stopScan()
    if (statusCb) {
      wx.offBLECharacteristicValueChange(statusCb)
      statusCb = null
    }
    if (connectedId) {
      await call(wx.closeBLEConnection, { deviceId: connectedId }).catch(() => {})
      connectedId = ''
    }
    wx.offBLEConnectionStateChange(onConnectionLost)
    wx.offBluetoothDeviceFound(onFound)
    // 适配器**不关**：关掉之后下次进来要重新 open，而 iOS 上有 1~2s 的冷启动延迟，
    // 用户会看到列表空着不动。会话结束只撤监听，适配器交给系统回收。
    adapterReady = false
  }

  return {
    startScan,
    stopScan,
    connect,
    discover,
    readInfo,
    waitValue,
    subscribeStatus,
    writeCredentials,
    writePairCode,
    onDisconnect,
    close,
    isConnected: () => !!connectedId,
    currentChunk: () => chunkSize
  }
}

module.exports = {
  SVC_UUID,
  CH_INFO,
  CH_CRED,
  CH_STATUS,
  CH_PAIR,
  STAGE,
  CODE,
  NAME_PREFIX,
  createSession,
  sortDevices,
  sleep
}
