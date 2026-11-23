/**
 * bind.js — 连接相框（蓝牙直连优先 / 配对码降级）
 *
 * 为什么改成蓝牙优先：原来的路径是「相框开热点 → 手机连热点（此时手机断网）→
 * 浏览器填 Wi-Fi → 回小程序出码 → 在相框触屏上戳 6 位数字」。十步里有三个高危点，
 * 其中「在 800×480 的触屏上敲 6 个数字」最劝退 —— 而手机就在用户手里。
 *
 * 蓝牙把这两件事都挪到手机上，用户只需要：靠近 → 选相框 →（选 Wi-Fi）→ 等完成。
 *
 * 三条必须守住的点：
 *   1. 配对码仍然**由后端生成**（POST /v1/devices/claim-code），小程序只是把它
 *      通过蓝牙递给相框。归属永远是服务端判的，前端不参与 claim，只是换了一条
 *      "把码送到设备"的路。这条不能为了省一次请求而改成设备侧出码 —— 那样
 *      归属判定就跑到设备上了。
 *   2. 绑定结果仍以 `/v1/households/me` 为准，不因为 STATUS 收到 BOUND 就宣布成功：
 *      设备说"我提交了"和服务端说"这个家多了一台"是两件事。
 *   3. 蓝牙任何一环失败都**不堵死**：底部永远留一条「相框搜不到？改用配对码」，
 *      走原来的出码流程。Android 上部分国产 ROM 关掉定位就扫不到 BLE 设备，
 *      没有这条降级路，用户会卡死在第一屏。
 */
const { API } = require('../../utils/constants')
const { get, post } = require('../../utils/request')
const ble = require('../../utils/ble')

/** 轮询确认绑定的间隔：相框提交后 1~2s 内落库，3s 足够快又不至于打爆接口 */
const POLL_INTERVAL = 3 * 1000
/** 兜底上限：claim code 的 TTL 是 600s，超过这轮就没意义了 */
const POLL_MAX = 10 * 60 * 1000
/** 扫不到设备就提示的最短等待：iOS 首次开启适配器要 1~2s，太早提示等于误报 */
const SCAN_HINT_MS = 8000

function pad2(n) {
  return n < 10 ? '0' + n : '' + n
}

function rssiText(rssi) {
  if (rssi >= -60) return '很近'
  if (rssi >= -75) return '较近'
  return '稍远'
}

Page({
  data: {
    /** scan | connecting | wifi | pairing | bound | code | error */
    scene: 'scan',
    devices: [],
    scanning: false,
    scanHint: '',
    target: null,

    /** 输入 Wi-Fi 用 */
    ssid: '',
    psk: '',
    pskVisible: false,
    wifiBusy: false,

    /** pairing 阶段的进度文案 */
    stepText: '',
    stepIndex: 0,

    deviceName: '',
    errorText: '',
    errorCanRetry: true,

    /** 降级：配对码 */
    digits: [],
    countdownText: '10:00',
    expired: false,
    waitingText: '正在等相框输入…'
  },

  _session: null,
  _found: {},
  _scanTimer: null,
  _hintTimer: null,
  _expiresAt: 0,
  _tick: null,
  _poll: null,
  _pollStartedAt: 0,
  _bound: false,
  _unsubStatus: null,
  _leaving: false,

  /* ------------------------------------------------------------ 生命周期 */

  onLoad() {
    this._session = ble.createSession()
    this.startScan()
  },

  onHide() {
    this.stopScan()
    this.stopTimers()
  },

  onShow() {
    // 从后台回来：配对码还在有效期内才继续等；蓝牙流程不自动续（用户在排队等结果时
    // 切出去多半是去开会话，回来该看到自己离开前的样子，而不是设备列表突然清空重扫）
    if (this.data.scene === 'code' && !this.data.expired) this.startTimers()
  },

  onUnload() {
    this._leaving = true
    this.stopScan()
    this.stopTimers()
    if (this._unsubStatus) {
      this._unsubStatus()
      this._unsubStatus = null
    }
    if (this._session) {
      this._session.close()
      this._session = null
    }
  },

  /* ------------------------------------------------------------ 扫描 */

  async startScan() {
    if (!this._session) return
    this._found = {}
    this.setData({ scene: 'scan', devices: [], scanning: true, scanHint: '', errorText: '' })

    this._hintTimer = setTimeout(() => {
      if (this.data.scene === 'scan' && this.data.devices.length === 0) {
        this.setData({ scanHint: '还没找到相框。请确认相框已通电，并且手机离它近一些。' })
      }
    }, SCAN_HINT_MS)

    try {
      await this._session.startScan((d) => this.onFound(d))
    } catch (err) {
      console.error('[bind] 蓝牙不可用', err)
      this.stopScan()
      // 蓝牙打不开（未授权 / 无适配器）不是"错误页"，是"换条路走"：直接给出码流程，
      // 用户的目标是连上相框，不是修蓝牙
      this.enterCodeScene(err.message || '')
    }
  },

  onFound(d) {
    if (this._leaving) return
    // 同一台设备会被反复上报（allowDuplicatesKey=true 是为了刷新 RSSI），自己去重
    const prev = this._found[d.deviceId]
    this._found[d.deviceId] = d
    if (prev && prev.rssi === d.rssi) return

    const list = ble
      .sortDevices(Object.keys(this._found).map((k) => this._found[k]))
      .map((x) => Object.assign({}, x, { signalText: rssiText(x.rssi) }))

    this.setData({ devices: list, scanHint: '' })
  },

  stopScan() {
    if (this._hintTimer) {
      clearTimeout(this._hintTimer)
      this._hintTimer = null
    }
    if (this._session) this._session.stopScan()
    if (this.data.scanning) this.setData({ scanning: false })
  },

  rescan() {
    this.startScan()
  },

  /* ------------------------------------------------------------ 连接 → 读信息 */

  async pick(e) {
    const deviceId = e.currentTarget.dataset.id
    const target = this._found[deviceId]
    if (!target || !this._session) return

    this.stopScan()
    this.setData({ scene: 'connecting', target, stepText: '正在连接 ' + target.name })

    try {
      await this._session.connect(deviceId)
      this._session.onDisconnect(() => this.onLost())
      await this._session.discover()

      const buf = await this._session.readInfo()
      const text = this.decodeUtf8(buf)
      let info = {}
      try {
        info = JSON.parse(text)
      } catch (err) {
        // 读回来的不是 JSON：固件版本不匹配（旧固件没这个特征）或分包没接全
        throw new Error('相框返回的信息无法识别，请升级相框固件后重试')
      }
      this.info = info

      if (info.paired) {
        // 已绑定：可能是本账号之前绑过（重装小程序 / 换手机），也可能是别人的相框。
        // 两种情况都不该在这里写码 —— 前者直接确认，后者必须让用户在相框上解除绑定。
        await this.finishIfAlreadyMine(info)
        return
      }

      if (info.wifi) {
        // 相框已经有 Wi-Fi：跳过选网屏，直接配对
        this.setData({ scene: 'pairing', stepIndex: 0, stepText: '正在准备配对…' })
        await this.doPair()
      } else {
        this.setData({ scene: 'wifi', ssid: '', psk: '', pskVisible: false })
        // 顺手把手机当前 Wi-Fi 名填进去：用户只需要输密码
        this.fillCurrentWifi()
      }
    } catch (err) {
      console.error('[bind] 连接相框失败', err)
      this.fail(err.message || '连接相框失败', true)
    }
  },

  /** ArrayBuffer → UTF-8 字符串。小程序没有 TextDecoder 的稳定实现，手写一遍 */
  decodeUtf8(buf) {
    const bytes = new Uint8Array(buf || new ArrayBuffer(0))
    let out = ''
    let i = 0
    while (i < bytes.length) {
      const c = bytes[i++]
      if (c < 0x80) {
        out += String.fromCharCode(c)
      } else if (c < 0xe0) {
        out += String.fromCharCode(((c & 0x1f) << 6) | (bytes[i++] & 0x3f))
      } else if (c < 0xf0) {
        out += String.fromCharCode(
          ((c & 0x0f) << 12) | ((bytes[i++] & 0x3f) << 6) | (bytes[i++] & 0x3f)
        )
      } else {
        i += 3 // 相框返回的 JSON 只有 ASCII，四字节字符不该出现，跳过即可
      }
    }
    return out
  },

  async finishIfAlreadyMine(info) {
    const household = await get(API.householdMe).catch(() => null)
    const devices = (household && household.devices) || []
    const mine = devices.filter((d) => (d.serial_no || d.sn || '') === info.sn)
    if (mine.length > 0) {
      this.stopScan()
      this.setData({ scene: 'bound', deviceName: mine[0].name || '相框' })
      return
    }
    this.stopScan()
    this.setData({
      scene: 'error',
      errorCanRetry: false,
      errorText: '这台相框已经绑定了别的账号。请在相框上长按屏幕解除绑定，再回来连接。'
    })
  },

  /* ------------------------------------------------------------ Wi-Fi */

  async fillCurrentWifi() {
    try {
      // Android 上必须先 startWifi 才能 getConnectedWifi（否则必报 fail）；
      // iOS 没有 startWifi 这一套，调用直接失败 —— 所以失败一律忽略，不要当错误处理。
      await new Promise((resolve) => {
        if (!wx.startWifi) return resolve()
        wx.startWifi({ success: resolve, fail: resolve })
      })
      const res = await new Promise((resolve, reject) =>
        wx.getConnectedWifi({ success: resolve, fail: reject })
      )
      const ssid = res && res.wifi && res.wifi.SSID
      if (ssid && !this.data.ssid) this.setData({ ssid })
    } catch (err) {
      // iOS 未授权定位 / Android 关了定位都会走到这里。不提示：手动输入一样能用，
      // 弹一个"请开启定位"反而把用户引到系统设置里去。
    }
  },

  onSsidInput(e) {
    this.setData({ ssid: e.detail.value })
  },

  onPskInput(e) {
    this.setData({ psk: e.detail.value })
  },

  togglePsk() {
    this.setData({ pskVisible: !this.data.pskVisible })
  },

  async submitWifi() {
    const ssid = (this.data.ssid || '').trim()
    const psk = this.data.psk || ''
    if (!ssid) {
      wx.showToast({ title: '请填写 Wi-Fi 名称', icon: 'none' })
      return
    }
    if (psk.length > 0 && psk.length < 8) {
      wx.showToast({ title: 'Wi-Fi 密码至少 8 位', icon: 'none' })
      return
    }

    this.setData({ wifiBusy: true, scene: 'pairing', stepIndex: 0, stepText: '正在发送 Wi-Fi 信息…' })

    try {
      // 先订阅状态再写：相框处理很快，先写后订阅会漏掉第一帧 CRED_OK
      this._unsubStatus = await this._session.subscribeStatus((s) => this.onStatus(s))
      await this._session.writeCredentials(ssid, psk)
      this.setData({ stepText: '正在连接 Wi-Fi…' })
      // 这里不等通知就往下走：CRED_OK / NET_UP 靠 onStatus 推，配对在 NET_UP 时触发
    } catch (err) {
      this.setData({ wifiBusy: false })
      this.fail(err.message || '发送 Wi-Fi 信息失败', true)
    }
  },

  /* ------------------------------------------------------------ 状态通知 */

  onStatus(s) {
    if (this._leaving) return
    if (s.stage === ble.STAGE.CRED_OK) {
      this.setData({ stepIndex: 1, stepText: '正在连接 Wi-Fi…' })
      return
    }
    if (s.stage === ble.STAGE.NET_UP) {
      this.setData({ stepIndex: 2, stepText: '相框已联网，正在完成配对…' })
      this.setData({ wifiBusy: false })
      // 联网成功才轮到配对码：此时相框才能连上后端去 claim
      this.doPair()
      return
    }
    if (s.stage === ble.STAGE.BOUND) {
      this.awaitBound()
      return
    }
    // stage 停在 IDLE 且带错误码
    if (s.code === ble.CODE.BAD_CRED) {
      this.setData({ wifiBusy: false, scene: 'wifi' })
      wx.showToast({ title: 'Wi-Fi 信息没收到，请再试一次', icon: 'none' })
    } else if (s.code === ble.CODE.CLAIM_FAILED) {
      this.fail('配对码被相框拒绝了，请重新连接再试一次', true)
    }
  },

  /* ------------------------------------------------------------ 配对 */

  async doPair() {
    try {
      if (!this._unsubStatus) {
        this._unsubStatus = await this._session.subscribeStatus((s) => this.onStatus(s))
      }
      this.setData({ stepIndex: 2, stepText: '正在完成配对…' })

      const res = await post(API.deviceClaimCode, {})
      const code = (res && res.code) || ''
      if (!/^\d{6}$/.test(code)) {
        throw Object.assign(new Error('配对码格式异常'), { code: 'BAD_CODE' })
      }
      const serverAt = res.expires_at ? new Date(res.expires_at).getTime() : 0
      const ttl = (res.expires_in || 600) * 1000
      this._expiresAt = serverAt > 0 ? serverAt : Date.now() + ttl

      await this._session.writePairCode(code)
      this.setData({ stepIndex: 3, stepText: '正在确认绑定结果…' })
      this.awaitBound()
    } catch (err) {
      console.error('[bind] 配对失败', err)
      this.fail(
        err && err.code === 'CLAIM_CODE_EXHAUSTED'
          ? '系统繁忙，请稍后重试'
          : err.message || '配对失败，请重试',
        true
      )
    }
  },

  /**
   * 等绑定落地。两条线并行：
   *   - 相框的 STATUS 通知（快，但它只说"我提交了"）
   *   - 服务端 /v1/households/me（慢半拍，但它是唯一的真相）
   * 任一条说"成了"都继续轮询到服务端确认，避免把"设备乐观成功"当最终结果。
   */
  awaitBound() {
    this._bound = false
    this._pollStartedAt = Date.now()
    if (this._poll) clearInterval(this._poll)
    this._poll = setInterval(() => this.checkBound(), POLL_INTERVAL)
    // 立刻查一次：很多情况下码提交时服务端已经落库了
    this.checkBound()
  },

  async checkBound() {
    if (this._bound || this._leaving) return
    if (Date.now() - this._pollStartedAt > POLL_MAX) {
      this.stopTimers()
      this.fail('相框没有确认绑定，请重新靠近连接一次', true)
      return
    }
    try {
      const household = await get(API.householdMe)
      const devices = (household && household.devices) || []
      if (devices.length === 0) return

      this._bound = true
      this.stopTimers()
      if (this._unsubStatus) {
        this._unsubStatus()
        this._unsubStatus = null
      }
      this.setData({
        scene: 'bound',
        stepText: '',
        deviceName: devices[0].name || '相框'
      })
    } catch (err) {
      // 网络抖一下就把用户从"等着"打成"失败"是最烦人的体验，下一轮再试
      console.warn('[bind] 轮询失败，下一轮再试', err)
    }
  },

  /* ------------------------------------------------------------ 失败 / 断开 */

  onLost() {
    if (this._leaving) return
    if (this.data.scene === 'bound') return
    this.fail('和相框的连接断开了，请靠近一点再试', true)
  },

  fail(text, canRetry) {
    this.stopScan()
    this.stopTimers()
    if (this._unsubStatus) {
      this._unsubStatus()
      this._unsubStatus = null
    }
    this.setData({
      scene: 'error',
      errorText: text,
      errorCanRetry: canRetry !== false,
      wifiBusy: false
    })
  },

  retry() {
    // 重试就是重开一轮：连接状态、MTU、订阅全都可能已经脏了，重建最省事
    if (this._session) this._session.close()
    this._session = ble.createSession()
    this.startScan()
  },

  /* ------------------------------------------------------------ 降级：配对码 */

  enterCodeScene(hint) {
    this.setData({
      scene: 'code',
      errorText: hint || '',
      expired: false
    })
    return this.generate()
  },

  useCodeInstead() {
    if (this._session) this._session.close()
    this._session = null
    this.enterCodeScene('')
  },

  /**
   * 从配对码退回蓝牙。
   *
   * 为什么需要这条回程：相框**没配网时屏上根本没有键盘**（只有「用手机连上相框」），
   * 这条降级路此时是死路 —— 用户会对着一个无处可输的码反复刷新。留一个反向入口，
   * 让他一步回到能找到设备的页面，比让他退出去重进小程序强。
   */
  useBleInstead() {
    this.stopTimers()
    if (this._session) this._session.close()
    this._session = ble.createSession()
    this.startScan()
  },

  async generate() {
    this._bound = false
    this.setData({ waitingText: '正在等相框输入…', expired: false })
    try {
      const res = await post(API.deviceClaimCode, {})
      const code = (res && res.code) || ''
      if (!/^\d{6}$/.test(code)) {
        throw Object.assign(new Error('配对码格式异常'), { code: 'BAD_CODE' })
      }
      const serverAt = res.expires_at ? new Date(res.expires_at).getTime() : 0
      const ttl = (res.expires_in || 600) * 1000
      this._expiresAt = serverAt > 0 ? serverAt : Date.now() + ttl

      this.setData({
        digits: code.split('').map((c, i) => ({ i: i, c: c })),
        countdownText: this.formatRemain(this._expiresAt - Date.now())
      })
      this.startTimers()
    } catch (err) {
      console.error('[bind] 生成配对码失败', err)
      // 「码池耗尽」和「网络坏了」要分开：前者等一会儿就好，后者要检查网络，
      // 给同一句文案会让用户对着没问题的 Wi-Fi 反复排查
      this.setData({
        scene: 'error',
        errorCanRetry: false,
        errorText:
          err && err.code === 'CLAIM_CODE_EXHAUSTED'
            ? '系统繁忙，请稍后重试'
            : '网络或服务异常，请稍后重试'
      })
    }
  },

  regenerate() {
    this.stopTimers()
    this.generate()
  },

  /* ------------------------------------------------------------ 计时器 */

  formatRemain(ms) {
    const total = Math.max(0, Math.ceil(ms / 1000))
    return pad2(Math.floor(total / 60)) + ':' + pad2(total % 60)
  },

  startTimers() {
    this.stopTimers()
    this._bound = false

    this._tick = setInterval(() => {
      const remain = this._expiresAt - Date.now()
      if (remain <= 0) {
        this.stopTimers()
        this.setData({ countdownText: '00:00', expired: true, waitingText: '' })
        return
      }
      this.setData({ countdownText: this.formatRemain(remain) })
    }, 1000)

    this._pollStartedAt = Date.now()
    this._poll = setInterval(() => this.checkBound(), POLL_INTERVAL)
  },

  stopTimers() {
    if (this._tick) {
      clearInterval(this._tick)
      this._tick = null
    }
    if (this._poll) {
      clearInterval(this._poll)
      this._poll = null
    }
    if (this._hintTimer) {
      clearTimeout(this._hintTimer)
      this._hintTimer = null
    }
  },

  /* ------------------------------------------------------------ 交互 */

  copyCode() {
    if (this.data.scene !== 'code' || this.data.expired) return
    const code = this.data.digits.map((d) => d.c).join('')
    if (!code) return
    wx.setClipboardData({
      data: code,
      success: () => wx.showToast({ title: '已复制', icon: 'none' })
    })
  },

  finish() {
    wx.switchTab({ url: '/pages/upload/upload' })
  }
})
