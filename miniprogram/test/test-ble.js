/**
 * utils/ble.js 行为断言
 *
 * 这一层最值得断言的不是"能不能连上"（那要真机），而是**字节**：
 *
 *   1. 凭据负载 `[总长 u8]SSID\0PASSWORD` —— 首片第 0 字节是总长，固件靠它判断收齐。
 *      写错一个字节，现象是"写入成功但相框毫无反应"，几乎不可能靠读代码发现。
 *   2. 分片大小 = MTU-3，且 MTU 协商失败必须退回 20 —— 退回不了就写不进去。
 *   3. 分片必须**逐片串行**。并发写会让 ATT 队列乱序，固件拼出来的 SSID 是错字节序，
 *      而它只会报 BAD_CRED，看不出是乱序。
 *   4. 广播认设备靠服务 UUID，不是名字（名字可能被别的设备占用）。
 *
 * 跑法：node test/test-ble.js
 */
const path = require('path')
const { makeAsserter } = require('/Users/huhonglin/.workbuddy/skills/wx-page-behavior-test/scripts/harness')

const { chk, truthy, exit } = makeAsserter()

const SVC = '9F7D0020-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_INFO = '9F7D0021-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_CRED = '9F7D0022-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_STATUS = '9F7D0023-3D5A-4F6B-9F8D-8B6F3A2C0001'
const CH_PAIR = '9F7D0024-3D5A-4F6B-9F8D-8B6F3A2C0001'

const ALL_CHARS = [CH_INFO, CH_CRED, CH_STATUS, CH_PAIR].map((u, i) => ({
  uuid: u,
  properties: { read: i < 2, write: i > 0, notify: i === 2 }
}))

/* ------------------------------------------------------------------ wx 假实现 */

let wxState = null

function makeWx(cfg = {}) {
  const listeners = { found: [], conn: [], chars: [] }
  const st = {
    listeners,
    writes: [],
    discoveryArg: null,
    connectArg: null,
    adapterOpened: 0,
    closedConn: [],
    writePending: [] // 用于验证串行：每个写请求把完成回调塞进来，由测试放行
  }
  wxState = st

  const wx = {
    openBluetoothAdapter: (o) => {
      st.adapterOpened++
      cfg.openErr ? o.fail(cfg.openErr) : o.success({})
    },
    onBluetoothDeviceFound: (cb) => listeners.found.push(cb),
    offBluetoothDeviceFound: (cb) => {
      listeners.found = listeners.found.filter((x) => x !== cb)
    },
    onBLEConnectionStateChange: (cb) => listeners.conn.push(cb),
    offBLEConnectionStateChange: (cb) => {
      listeners.conn = listeners.conn.filter((x) => x !== cb)
    },
    startBluetoothDevicesDiscovery: (o) => {
      st.discoveryArg = o
      cfg.discoveryErr ? o.fail(cfg.discoveryErr) : o.success({})
    },
    stopBluetoothDevicesDiscovery: (o) => o.success && o.success({}),
    createBLEConnection: (o) => {
      st.connectArg = o
      cfg.connectErr ? o.fail(cfg.connectErr) : o.success({})
    },
    setBLEMTU: (o) => {
      if (cfg.mtuFail) o.fail({ errCode: 10008, errMsg: 'setMTU:fail' })
      else o.success({ mtu: cfg.mtu || 64 })
    },
    getBLEDeviceServices: (o) =>
      o.success({ services: cfg.services || [{ uuid: SVC, isPrimary: true }] }),
    getBLEDeviceCharacteristics: (o) =>
      o.success({ characteristics: cfg.chars || ALL_CHARS }),
    readBLECharacteristicValue: (o) => {
      // 真实行为：success 只是"请求已发出"，值随后经 onBLECharacteristicValueChange 回来
      o.success({})
      const payload = cfg.readPayload || new Uint8Array([0x7b, 0x7d]) // "{}"
      setTimeout(() => emitChar(o.characteristicId, payload), 0)
    },
    writeBLECharacteristicValue: (o) => {
      st.writes.push(o)
      if (cfg.manualWrite) st.writePending.push(o)
      else o.success({})
    },
    notifyBLECharacteristicValueChange: (o) => (cfg.notifyErr ? o.fail(cfg.notifyErr) : o.success({})),
    onBLECharacteristicValueChange: (cb) => listeners.chars.push(cb),
    offBLECharacteristicValueChange: (cb) => {
      listeners.chars = listeners.chars.filter((x) => x !== cb)
    },
    closeBLEConnection: (o) => {
      st.closedConn.push(o.deviceId)
      o.success && o.success({})
    }
  }

  function emitChar(characteristicId, value) {
    const bytes = value instanceof Uint8Array ? value : new Uint8Array(value)
    const res = {
      deviceId: st.connectArg ? st.connectArg.deviceId : 'AA:BB',
      serviceId: SVC,
      characteristicId: String(characteristicId).toUpperCase(),
      value: bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength)
    }
    st.listeners.chars.slice().forEach((cb) => cb(res))
  }

  st.emitChar = emitChar
  return wx
}

globalThis.wx = makeWx({})

// wx 在模块内部被引用，必须在设置好之后 require
const ble = require(path.join(__dirname, '..', 'utils', 'ble'))

const sleep0 = () => new Promise((r) => setTimeout(r, 0))
const bytesOf = (arrBuf) => Array.from(new Uint8Array(arrBuf))

/* ------------------------------------------------------------------ 装载一个会话 */

async function session(cfg = {}) {
  globalThis.wx = makeWx(cfg)
  const s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  return s
}

;(async () => {
  /* ============ 1. 广播解析 ============ */
  const d1 = ble.parseDevice ? null : null // parseDevice 不对外导出，走 session 的回调验证

  // 通过 startScan 的发现回调验证解析规则
  globalThis.wx = makeWx({})
  let s = ble.createSession()
  const found = []
  await s.startScan((d) => found.push(d))

  const fire = (devs) => wxState.listeners.found.forEach((cb) => cb({ devices: devs }))

  fire([{ deviceId: '1', name: '相册-586C', advertisServiceUUIDs: [SVC], RSSI: -50 }])
  chk('1.1 UUID + 名字都认', found.length, 1)
  chk('1.2 短名去掉前缀', found[0].shortName, '586C')

  fire([{ deviceId: '2', advertisServiceUUIDs: [SVC], RSSI: -60 }])
  chk('1.3 只有 UUID 没名字也认（iOS 名字在扫描响应里）', found.length, 2)
  chk('1.4 没名字给个兜底', found[1].shortName, '相框')

  fire([{ deviceId: '3', name: '相册-9999', RSSI: -40 }])
  chk('1.5 只有名字没 UUID 也认', found.length, 3)

  fire([{ deviceId: '4', name: '别人的手环', advertisServiceUUIDs: ['0000FEE0-0000-1000-8000-00805F9B34FB'], RSSI: -20 }])
  chk('1.6 不是我们的设备直接丢（列表里不能出现邻居的东西）', found.length, 3)

  // 大小写：iOS 报小写，Android 报大写，两种都要认
  fire([{ deviceId: '5', name: 'x', advertisServiceUUIDs: [SVC.toLowerCase()], RSSI: -30 }])
  chk('1.7 UUID 大小写不敏感', found.length, 4)

  const before = found.length
  await s.stopScan()
  fire([{ deviceId: '6', name: '相册-0000', RSSI: -10 }])
  chk('1.8 停扫后不再回调页面（监听保留给下一次搜索复用）', found.length, before)

  /* ============ 2. 排序 ============ */
  const sorted = ble.sortDevices([
    { deviceId: 'b', rssi: -80 },
    { deviceId: 'a', rssi: -40 },
    { deviceId: 'c', rssi: -40 }
  ])
  chk('2.1 信号强的在前', sorted[0].deviceId, 'a')
  chk('2.2 同信号按 deviceId 稳定排序（列表不能跳来跳去）', sorted[1].deviceId, 'c')

  /* ============ 3. 搜索参数 ============ */
  globalThis.wx = makeWx({})
  s = ble.createSession()
  await s.startScan(() => {})
  chk('3.1 按服务 UUID 过滤（少收无关设备）', wxState.discoveryArg.services[0], SVC)
  chk('3.2 允许重复上报（否则 RSSI 永远停在第一次的值）', wxState.discoveryArg.allowDuplicatesKey, true)

  /* ============ 4. MTU 协商 ============ */
  s = await session({ mtu: 64 })
  chk('4.1 协商成功后的包长 = MTU-3', s.currentChunk(), 61)

  s = await session({ mtuFail: true })
  chk('4.2 协商失败退回 20（不因省几个往返就连不上）', s.currentChunk(), 20)

  s = await session({ mtu: 23 })
  chk('4.3 协商到小 MTU 也不低于 20', s.currentChunk(), 20)

  /* ============ 5. 凭据负载 ============ */
  s = await session({ mtu: 64 })
  await s.writeCredentials('家里的WiFi', 'password123')
  chk('5.1 一条凭据只发一片（39 字节 < 61）', wxState.writes.length, 1)

  const SSID = '家里的WiFi'
  const PSK = 'password123'
  const ssidBytes = Buffer.byteLength(SSID, 'utf8')
  const pskBytes = Buffer.byteLength(PSK, 'utf8')

  let b = bytesOf(wxState.writes[0].value)
  chk('5.2 首字节是总长（不含它自己，且按字节不按字）', b[0], ssidBytes + 1 + pskBytes)
  chk('5.3 总长与实际字节数自洽', b.length - 1, b[0])
  chk('5.4 分隔符是单个 0x00', b.indexOf(0), ssidBytes + 1)
  // 中文字符串按 UTF-8 的字节走，不能被 &0xff 截断成单字节
  chk(
    '5.5 SSID 按 UTF-8 编码',
    Buffer.from(b.slice(1, 1 + ssidBytes)).toString('utf8'),
    SSID
  )
  chk('5.6 密码也按 UTF-8 原样跟在分隔符后', Buffer.from(b.slice(ssidBytes + 2)).toString('utf8'), PSK)

  // 空密码（开放网络）也要能发：只有一个分隔符
  globalThis.wx = makeWx({ mtu: 64 })
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  await s.writeCredentials('FreeWiFi', '')
  b = bytesOf(wxState.writes[0].value)
  chk('5.6 开放网络（无密码）也合法', b[0], 'FreeWiFi'.length + 1)
  chk('5.7 末尾就是分隔符', b[b.length - 1], 0)

  // 超长保护
  let threw = ''
  try {
    await s.writeCredentials('x'.repeat(200), 'y'.repeat(100))
  } catch (e) {
    threw = e.message
  }
  chk('5.8 超过 255 字节要拒绝（u8 装不下，硬发就是静默截断）', threw, 'Wi-Fi 名称或密码过长')

  threw = ''
  try {
    await s.writeCredentials('', 'password123')
  } catch (e) {
    threw = e.message
  }
  chk('5.9 空 SSID 拒绝', threw, 'Wi-Fi 名称不能为空')

  /* ============ 6. 分片与串行 ============ */
  globalThis.wx = makeWx({ mtu: 23, manualWrite: true })
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  chk('6.1 小 MTU 下每片 20 字节', s.currentChunk(), 20)

  const p = s.writeCredentials('A'.repeat(30), 'B'.repeat(30)) // 61 字节 + 1 = 62 → 4 片
  await sleep0()
  chk('6.2 只发了第一片就停下等回调（串行）', wxState.writes.length, 1)

  // 逐片放行
  for (let i = 0; i < 10; i++) {
    const pending = wxState.writePending.shift()
    if (!pending) break
    pending.success({})
    await sleep0()
    await sleep0()
  }
  await p
  chk('6.3 62 字节 / 20 = 4 片', wxState.writes.length, 4)

  const chunks = wxState.writes.map((w) => bytesOf(w.value))
  chk('6.4 第一片带总长字节', chunks[0][0], 61)
  chk('6.5 各片长度符合 20 上限', chunks.every((c) => c.length <= 20), true)
  chk('6.6 拼起来首字节 + 总长 = 全长', chunks.reduce((n, c) => n + c.length, 0), 62)
  chk('6.7 写入类型是有响应（无响应写在 MTU 边缘会丢片）', wxState.writes[0].writeType, 'write')

  /* ============ 7. 配对码 ============ */
  globalThis.wx = makeWx({ mtu: 64 })
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  await s.writePairCode('012345')
  b = bytesOf(wxState.writes[0].value)
  chk('7.1 正好 6 字节 ASCII', b.length, 6)
  chk('7.2 逐位转 ASCII（不是 BCD）', b.join(','), '48,49,50,51,52,53')
  chk('7.3 走 PAIR 特征', wxState.writes[0].characteristicId, CH_PAIR)

  threw = ''
  try {
    await s.writePairCode('12345')
  } catch (e) {
    threw = e.message
  }
  chk('7.4 不是 6 位就不发（设备侧整串校验，发了也是被拒）', threw, '配对码必须是 6 位数字')

  threw = ''
  try {
    await s.writePairCode('abcdef')
  } catch (e) {
    threw = e.message
  }
  chk('7.5 非数字拒绝', threw, '配对码必须是 6 位数字')

  /* ============ 8. 特征发现 ============ */
  globalThis.wx = makeWx({ services: [{ uuid: '0000FFF0-0000-1000-8000-00805F9B34FB' }] })
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  threw = ''
  try {
    await s.discover()
  } catch (e) {
    threw = e.message
  }
  chk('8.1 没有我们的服务 → 提示固件版本不匹配（用户该做的是升级）', threw.indexOf('固件版本不匹配') >= 0, true)

  globalThis.wx = makeWx({ chars: [ALL_CHARS[0], ALL_CHARS[1], ALL_CHARS[2]] })
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  threw = ''
  try {
    await s.discover()
  } catch (e) {
    threw = e.message
  }
  chk('8.2 少一个特征也直接失败（别等写到那一步才报 10005）', threw.indexOf('固件版本不匹配') >= 0, true)

  globalThis.wx = makeWx({})
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  await s.discover()
  chk('8.3 四个特征齐全则通过', true, true)

  /* ============ 9. 读 INFO 的时序 ============ */
  globalThis.wx = makeWx({
    readPayload: new Uint8Array(
      '{"sn":"SN-1","paired":0,"wifi":1}'.split('').map((c) => c.charCodeAt(0))
    )
  })
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  const infoBuf = await s.readInfo()
  const infoText = Array.from(new Uint8Array(infoBuf)).map((c) => String.fromCharCode(c)).join('')
  chk('9.1 先挂监听再发读请求，第一帧不会丢', infoText, '{"sn":"SN-1","paired":0,"wifi":1}')

  /* ============ 10. STATUS 通知 ============ */
  globalThis.wx = makeWx({})
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  const stages = []
  const unsub = await s.subscribeStatus((x) => stages.push(x))
  wxState.emitChar(CH_STATUS, new Uint8Array([2, 0]))
  wxState.emitChar(CH_STATUS, new Uint8Array([3, 0]))
  chk('10.1 收到两帧', stages.length, 2)
  chk('10.2 解出 stage', stages.map((x) => x.stage).join(','), '2,3')
  // 半帧/残帧不能当成状态
  wxState.emitChar(CH_STATUS, new Uint8Array([2]))
  chk('10.3 不足 2 字节的残帧丢弃', stages.length, 2)
  unsub()
  wxState.emitChar(CH_STATUS, new Uint8Array([1, 0]))
  chk('10.4 取消订阅后不再回调', stages.length, 2)

  /* ============ 11. 断开与关闭 ============ */
  globalThis.wx = makeWx({})
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  let lost = 0
  s.onDisconnect(() => lost++)
  wxState.listeners.conn.forEach((cb) => cb({ deviceId: 'AA:BB', connected: false }))
  chk('11.1 断开事件透出', lost, 1)
  chk('11.2 断开后 isConnected 为假（否则后续写会一路报 10006）', s.isConnected(), false)

  globalThis.wx = makeWx({})
  s = ble.createSession()
  await s.startScan(() => {})
  await s.connect('AA:BB')
  await s.close()
  chk('11.3 close 会主动断开连接', wxState.closedConn[0], 'AA:BB')
  chk('11.4 close 后不留发现回调（重进页面不能收到两份）', wxState.listeners.found.length, 0)

  /* ============ 12. 错误翻译 ============ */
  globalThis.wx = makeWx({ openErr: { errCode: 10001, errMsg: 'openBluetoothAdapter:fail' } })
  s = ble.createSession()
  threw = ''
  try {
    await s.startScan(() => {})
  } catch (e) {
    threw = e.message
  }
  chk('12.1 10001 翻成"请允许使用蓝牙"（去开权限，不是去开开关）', threw, '请允许小程序使用蓝牙')

  globalThis.wx = makeWx({ openErr: { errCode: 10009 } })
  s = ble.createSession()
  threw = ''
  try {
    await s.startScan(() => {})
  } catch (e) {
    threw = e.message
  }
  chk('12.2 10009 翻成系统版本过低', threw, '系统版本过低，不支持蓝牙')

  /* ============ 13. 常量与固件头文件对齐 ============ */
  chk('13.1 服务 UUID 与 app_ble.h 一致', ble.SVC_UUID, SVC)
  chk('13.2 PAIR 特征 UUID 一致', ble.CH_PAIR, CH_PAIR)
  chk('13.3 stage 取值与 app_ble_stage_t 一致', [ble.STAGE.IDLE, ble.STAGE.CRED_OK, ble.STAGE.NET_UP, ble.STAGE.BOUND].join(','), '0,1,2,3')
  chk('13.4 code 取值与 app_ble_code_t 一致', [ble.CODE.OK, ble.CODE.BAD_CRED, ble.CODE.CLAIM_FAILED, ble.CODE.PENDING].join(','), '0,1,2,3')
  chk('13.5 广播名前缀与固件 prov_ap_ssid 派生的一致', ble.NAME_PREFIX, '相册-')

  exit()
})()
