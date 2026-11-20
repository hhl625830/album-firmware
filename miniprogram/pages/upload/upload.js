/**
 * upload.js — 选图上传页
 *
 * 设计规格：docs/design/pages/upload-v1.0.md（V1.3）
 *
 * 链路：选图 → 隐私闸门 → 三层转码（串行，单 canvas）→ 申请票 → 三层 PUT（并发单位=照片，≤3）
 *      → confirm 回填 etags → 已完成
 *
 * 续传（开发文档 §6.3）：每层 PUT 成功即把 ETag 落盘，重进页面按 upload_id 还原，
 * 已完成的层直接跳过。票过期则降级为普通重传 —— 契约没有续签接口，不假装能续。
 */
const { UPLOAD_ERROR_TEXT, UPLOAD_ERROR_RETRYABLE, LIMITS } = require('../../utils/constants')
const { formatBytes } = require('../../utils/format')
const privacy = require('../../utils/privacy')
const { transcode } = require('../../utils/transcode')
const uploader = require('../../utils/uploader')
const resume = require('../../utils/resume')
const store = require('../../utils/store')

let seq = 0

Page({
  data: {
    items: [],
    /** idle | uploading | done */
    phase: 'idle',
    doneCount: 0,
    failedCount: 0,
    btnText: '请先选择照片',
    btnDisabled: true,
    /** noop | upload | finish —— 不靠文案判断点击行为，改文案不会把逻辑改坏 */
    btnMode: 'noop',
    /** 续传提示条（upload-v1.0.md §6 变体）：{ visible, text } */
    resumeBanner: { visible: false, text: '' }
  },

  onLoad() {
    /** 上传是否正在进行：防止重复点主按钮起第二条流水线 */
    this._uploading = false
    this.restore()
  },

  onReady() {
    // 提前取一次 canvas 节点：缺节点要在进入页面时就暴露，不能等用户选完图才报错
    this.getCanvasNode().catch(() => {
      wx.showToast({ title: '图片处理组件未就绪', icon: 'none' })
    })
  },

  onUnload() {
    /*
     * E-09：页面销毁必须了断在途请求。
     * 只清定时器不够 —— 真实 PUT 是长连接，不 abort 会一直占着连接继续跑，
     * 用户已离开页面却还在消耗流量，且回调回来时 setData 会打到一个已销毁的页面。
     * 这里按 item.id 令牌全部中止。
     */
    const items = this.data.items || []
    items.forEach((it) => uploader.abort(it.id))
  },

  /**
   * 恢复上次未完成的上传（开发文档 §6.3）。
   *
   * 三种落点，界面必须分清：
   *   1. 票还在有效期内 → 真续传：跳过已完成层，进度从已完成字节起算
   *   2. 票已过期       → 仍进列表「待上传」，点上传会重新申请票走完整链路
   *   3. 本地文件被回收 → 单独一行「原图已失效」，只给「移除」，不静默消失
   */
  restore() {
    /*
     * ⚠️ 必须先把 resume.load() 包进 promise 链，不能直接 `return resume.load().then(...)`。
     * resume 内部读 wx.getStorageSync，存储不可用时它是**同步抛**的 —— 那样 restore() 本身就
     * 抛了，onLoad 里没有 catch，页面直接白屏、用户连重新选图的机会都没有。
     * 包一层之后，同步抛与异步 reject 都走同一个 .catch。
     */
    return Promise.resolve()
      .then(() => resume.load())
      .then(({ restorable, lost }) => {
        if (!restorable || restorable.length === 0) {
          if (lost && lost.length) {
            this.setData({ items: lost.map((r) => this.buildLostItem(r)) }, () =>
              this.refreshButton()
            )
          }
          return
        }

        const items = restorable.map((r) => resume.toItem(r))
        const lostItems = (lost || []).map((r) => this.buildLostItem(r))
        // 只有带有效票的才自动接着传：续传用的是原票面 URL，不产生新资产
        const auto = items.filter((it) => it.ticket)

        this.setData(
          {
            items: items.concat(lostItems),
            resumeBanner: this.bannerOf(items, auto.length > 0)
          },
          () => {
            this.refreshButton()
            if (auto.length > 0) this.startUpload()
          }
        )
      })
      .catch((e) => {
        // 恢复失败不能挡住用户重新选图
        console.error('[upload] 恢复续传记录失败', (e && e.message) || e)
      })
  },

  /**
   * 续传提示条文案。
   *
   * 「原图已失效」不进提示条：它们已经是列表里的独立行、行内自带原因，
   * 再塞进提示条会让单行文案超宽（设计稿限定 ≤560 宽、单行 44 高）。
   */
  bannerOf(items, willAuto) {
    const n = items.length
    if (n === 0) return { visible: false, text: '' }
    return {
      visible: true,
      text: willAuto
        ? '上次有 ' + n + ' 张没传完，已为你继续'
        : '上次有 ' + n + ' 张没传完，点「上传 ' + n + ' 张」继续'
    }
  },

  dismissBanner() {
    // 只关提示条，不中断上传
    this.setData({ resumeBanner: { visible: false, text: '' } })
  },

  /** 本地三层文件已被系统回收：既不能续也不能重传，只能请用户重新选图 */
  buildLostItem(record) {
    return {
      id: 'r_' + record.key,
      resumeKey: record.key,
      name: record.name || '照片',
      path: '',
      size: record.originSize || 0,
      sizeText: formatBytes(record.originSize || 0),
      status: 'failed',
      errorCode: 'SOURCE_LOST',
      errorText: UPLOAD_ERROR_TEXT.SOURCE_LOST,
      retryable: false,
      progress: 0,
      layers: null,
      derivedText: '',
      contentSha256: '',
      capturedAt: ''
    }
  },

  /**
   * 选择照片：必须 original，否则拿不到 ≥1024px 的原图做 L0。
   *
   * 注意：chooseMedia 是隐私接口，未同意隐私指引时调用会直接 fail，
   * 因此必须先过 privacy.ensureAuthorized() 这道闸门，不能让用户点了没反应。
   */
  chooseImages() {
    privacy
      .ensureAuthorized()
      .then(() => this.doChooseImages())
      .catch(() => {
        wx.showToast({ title: '未同意隐私指引，无法访问相册', icon: 'none' })
      })
  },

  doChooseImages() {
    wx.chooseMedia({
      count: 9,
      mediaType: ['image'],
      sourceType: ['album'],
      sizeType: ['original'],
      success: (res) => {
        const added = res.tempFiles.map((f) => this.buildItem(f))
        this.setData({ items: this.data.items.concat(added) }, () => {
          this.refreshButton()
          // canvas 只有一个，转码必须串行，不能并发
          this.runTranscode()
        })
      },
      fail: (err) => {
        const msg = (err && err.errMsg) || ''
        // 用户主动取消不提示
        if (/cancel/.test(msg)) return
        // 兜底：授权状态被用户在其他入口改掉时，平台也会在这里拒绝
        if (/privacy/i.test(msg)) {
          privacy.refreshSetting()
          wx.showToast({ title: '未同意隐私指引，无法访问相册', icon: 'none' })
          return
        }
        wx.showToast({ title: '无法访问相册，请检查权限', icon: 'none' })
      }
    })
  },

  buildItem(file) {
    seq += 1
    const size = file.size || 0
    const tooLarge = size > LIMITS.ORIGIN_MAX_BYTES
    const name = (file.tempFilePath || '').split('/').pop() || '照片'
    return {
      id: 'local_' + seq,
      /* 续传记录的本地键：一旦生成就不再变，换票也不会换键 */
      resumeKey: resume.makeKey(),
      name: name,
      path: file.tempFilePath,
      size: size,
      sizeText: formatBytes(size),
      /*
       * 选完图先入「转码中」，不是直接「待上传」。
       * 转码没跑完就允许上传，等于把原图和元数据一起发出去 —— 违反「本期不上传原始原图」。
       */
      status: tooLarge ? 'failed' : 'transcoding',
      errorCode: tooLarge ? 'TOO_LARGE' : '',
      errorText: tooLarge ? UPLOAD_ERROR_TEXT.TOO_LARGE : '',
      retryable: tooLarge ? UPLOAD_ERROR_RETRYABLE.TOO_LARGE : true,
      progress: 0,
      /* 转码产物，成功后才有值 */
      layers: null,
      derivedText: '',
      contentSha256: '',
      capturedAt: ''
    }
  },

  /** 取离屏 canvas 节点，供三层转码使用 */
  getCanvasNode() {
    if (this._canvasNode) return Promise.resolve(this._canvasNode)
    return new Promise((resolve, reject) => {
      wx.createSelectorQuery()
        .in(this)
        .select('#tc-canvas')
        .fields({ node: true })
        .exec((res) => {
          const node = res && res[0] && res[0].node
          if (!node) {
            reject(new Error('canvas node missing'))
            return
          }
          this._canvasNode = node
          resolve(node)
        })
    })
  },

  /**
   * 串行转码队列。canvas 只有一个实例，并发绘制会互相覆盖，
   * 因此一次只处理一张，处理完再取下一张。
   */
  runTranscode() {
    if (this._tcRunning) return

    const next = this.data.items.find((it) => it.status === 'transcoding')
    if (!next) {
      this.refreshButton()
      return
    }

    this._tcRunning = true
    this.getCanvasNode()
      .then((canvas) =>
        transcode({ path: next.path, size: next.size, name: next.name }, canvas)
      )
      .then((res) => {
        this.patchItem(next.id, {
          status: 'pending',
          layers: res.layers,
          contentSha256: res.contentSha256,
          capturedAt: res.capturedAt || '',
          derivedText: '三层 ' + formatBytes(res.totalBytes),
          exifFree: res.exifFree
        })
        if (res.sourceHadGps) {
          console.info('[upload] 原图含 GPS，已在 L0 中剥离', next.name)
        }
        if (!res.exifFree) {
          console.error('[upload] L0 元数据未剥净', next.name)
        }
      })
      .catch((err) => {
        const code = (err && err.code) || 'EXIF_INVALID'
        this.patchItem(next.id, {
          status: 'failed',
          errorCode: code,
          errorText: UPLOAD_ERROR_TEXT[code] || '照片处理失败',
          retryable: UPLOAD_ERROR_RETRYABLE[code] !== false
        })
      })
      .then(() => {
        this._tcRunning = false
        this.runTranscode()
      })
  },

  /** 移除一项（不可重试的失败项走这里） */
  removeItem(e) {
    const id = e.currentTarget.dataset.id
    const target = this.data.items.find((it) => it.id === id)
    // 用户主动放弃这张：续传记录一并清掉，否则下次进页面又「恢复」出来了
    if (target && target.resumeKey) resume.remove(target.resumeKey)
    const items = this.data.items.filter((it) => it.id !== id)
    this.setData({ items }, () => this.refreshButton())
  },

  /** 重试单项：转码没成过的走转码，转码成了的才走上传 */
  retryItem(e) {
    const id = e.currentTarget.dataset.id
    const target = this.data.items.find((it) => it.id === id)
    if (!target) return

    const backTo = target.layers ? 'pending' : 'transcoding'
    const items = this.data.items.map((it) =>
      it.id === id
        ? Object.assign({}, it, {
            status: backTo,
            // 保留起点进度：已完成层的 ETag 还在，进度不该退回 0
            progress: backTo === 'transcoding' ? 0 : it.progress || 0,
            errorCode: '',
            errorText: ''
          })
        : it
    )
    this.setData({ items }, () => {
      this.refreshButton()
      if (backTo === 'transcoding') this.runTranscode()
      else this.startUpload()
    })
  },

  /**
   * 起一批上传。
   * 并发单位是照片（≤3），一张内部三层串行：
   * 平台侧在途 PUT 峰值就是 3，既不触发域名并发限制，也让进度逐张推进。
   */
  startUpload() {
    if (this._uploading) return

    const targets = this.data.items.filter((it) => it.status === 'pending')
    if (targets.length === 0) return

    this._uploading = true
    // 先把全部待传项标成「排队中」，再由并发池把前 3 张转成「上传中」
    const queued = this.data.items.map((it) =>
      it.status === 'pending' ? Object.assign({}, it, { status: 'queued' }) : it
    )
    this.setData({ items: queued, phase: 'uploading' }, () => this.refreshButton())

    // 用刚算出的数组，不回头读 this.data：setData 的视图更新是异步的，回读会踩空
    const list = queued.filter((it) => it.status === 'queued')

    uploader
      .runPool(list, LIMITS.CONCURRENT_UPLOAD, (item) => this.uploadOne(item))
      .then(() => {
        this._uploading = false
        // 上一轮进行中点过「重试」的项会落在 pending，这里接着传，不让它卡住
        if (this.data.items.some((it) => it.status === 'pending')) {
          this.startUpload()
          return
        }
        this.checkAllDone()
      })
  },

  /**
   * 单张：票 → 三层 PUT → confirm。
   *
   * 续传在这一层收口：`resume.ticket` 存在就从已完成层之后接着 PUT，
   * 每层成功立刻落盘 ETag —— 进程被杀也不会丢掉「已传完」这个事实。
   */
  uploadOne(item) {
    const key = item.resumeKey
    this.patchItem(item.id, {
      status: 'uploading',
      progress: item.progress || 0,
      errorCode: '',
      errorText: ''
    })

    return uploader
      .uploadAsset({
        item: item,
        token: item.id,
        keys: uploader.makeKeys(),
        resume: item.ticket ? { ticket: item.ticket, etags: item.etags || {} } : null,
        onProgress: (pct) => this.patchItem(item.id, { progress: pct }),
        onTicket: (ticket, ctx) => {
          // 续传用的是原记录，不必重写；只有新票/换票才落盘（换票 = 新 upload_id，ETag 作废）
          if (ctx.resuming) return
          resume.save(resume.fromTicket(item, key, ticket, ctx.etags, resume.find(key)))
        },
        onLayerDone: (layer, etags) => resume.patch(key, { etags })
      })
      .then((res) => {
        /*
         * confirm 成功只代表「传完了」，不代表「能搜到」。
         * 索引是另一条状态机，这里如实把 index_status 显示出来，
         * 不能让用户以为传完就能对着相框喊出来。
         */
        // 落库了，续传记录没有存在价值，删掉避免下次误恢复成待上传
        resume.remove(key)
        const indexText =
          res.indexStatus === 'ready'
            ? '可搜索'
            : res.deduped
            ? '已在相册中'
            : '索引中'
        this.patchItem(item.id, {
          status: 'done',
          progress: 100,
          assetId: res.assetId,
          indexStatus: res.indexStatus,
          derivedText: item.derivedText ? item.derivedText + ' · ' + indexText : indexText
        })
        // 首页的「最近照片」是另一份数据拷贝：不标记的话传完切回首页看不到这张
        store.markAssetsChanged()
      })
      .catch((err) => {
        // 页面已卸载导致的 abort 不是失败，不该在界面上留一条红字；
        // 记录保留，下次进页面继续续传
        if (err && err.aborted) return
        if (err && err.staleTicket) {
          // 两轮票都过期：手上的 ETag 属于已作废的 upload_id，不清掉下次会拿它配新票
          resume.patch(key, { etags: {} })
          this.patchItem(item.id, { progress: 0, etags: {}, ticket: null })
        }
        this.markFailed(item.id, err)
      })
  },

  /** 错误归类：契约 5 类原样透传，服务端故障单独一类（不伪装成网络问题） */
  markFailed(id, err) {
    const raw = (err && err.code) || ''
    const known = !!UPLOAD_ERROR_TEXT[raw]
    const code = known ? raw : 'SERVER'
    this.patchItem(id, {
      status: 'failed',
      errorCode: code,
      errorText: UPLOAD_ERROR_TEXT[code],
      retryable: UPLOAD_ERROR_RETRYABLE[code] !== false
      /*
       * 不把 progress 清零：失败的这张已完成层的字节还在，ETag 也还在记录里，
       * 下次续传的起点就是它。清零会让「续传」看起来像从头开始。
       */
    })
    if (!known) {
      console.error('[upload] 服务端失败', raw, (err && err.message) || '')
    }
  },

  patchItem(id, patch) {
    const items = this.data.items.map((it) => (it.id === id ? Object.assign({}, it, patch) : it))
    this.setData({ items }, () => this.refreshButton())
  },

  checkAllDone() {
    const active = this.data.items.filter(
      (it) =>
        it.status === 'pending' ||
        it.status === 'queued' ||
        it.status === 'uploading' ||
        it.status === 'transcoding'
    )
    if (active.length === 0) {
      this.setData({ phase: 'done' })
      this.refreshButton()
    }
  },

  refreshButton() {
    const items = this.data.items
    const total = items.length
    const done = items.filter((it) => it.status === 'done').length
    const failed = items.filter((it) => it.status === 'failed').length
    // 不可重试的失败（如原图已失效）不能算进「重试 N 张」，否则点了没反应
    const retryableFailed = items.filter((it) => it.status === 'failed' && it.retryable).length
    const transcoding = items.filter((it) => it.status === 'transcoding').length
    const active = items.filter(
      (it) => it.status === 'pending' || it.status === 'queued' || it.status === 'uploading'
    ).length

    let btnText = ''
    let btnDisabled = false
    let btnMode = 'noop'

    if (total === 0) {
      btnText = '请先选择照片'
      btnDisabled = true
    } else if (transcoding > 0) {
      // 转码未完成不允许上传：此时还没有 L0/L1/L2，也没有 content_sha256
      btnText = '正在处理 ' + transcoding + ' 张…'
      btnDisabled = true
    } else if (this.data.phase === 'uploading' && active > 0) {
      /*
       * 进度取各张进度的平均，而不是「已 confirm 张数 / 总数」。
       * 后者在第一张落库前恒为 0%，用户会觉得卡住了；
       * 而 confirm 之前 PUT 其实已经传完 —— 进度该反映传输，落库与否由每张的状态行表达。
       * 分母排除已失败项，否则失败一张就永远到不了 100%。
       */
      const live = Math.max(1, total - failed)
      const sum = items.reduce((s, it) => {
        if (it.status === 'done') return s + 100
        if (it.status === 'uploading' || it.status === 'queued') return s + (it.progress || 0)
        return s
      }, 0)
      btnText = '上传中 ' + Math.round(sum / live) + '%'
      btnDisabled = true
    } else if (retryableFailed > 0 && active === 0) {
      btnText = '重试 ' + retryableFailed + ' 张'
      btnDisabled = false
      btnMode = 'upload'
    } else if (active > 0) {
      btnText = '上传 ' + active + ' 张'
      btnDisabled = false
      btnMode = 'upload'
    } else {
      // 没有可做的事：全部完成，或剩余项都不可重试
      btnText = '完成'
      btnDisabled = false
      btnMode = 'finish'
    }

    this.setData({ doneCount: done, failedCount: failed, btnText, btnDisabled, btnMode })
  },

  onMainTap() {
    if (this.data.btnDisabled) return
    if (this.data.btnMode === 'finish') {
      wx.switchTab({ url: '/pages/home/home' })
      return
    }
    if (this.data.btnMode === 'upload') this.startUpload()
  },

  goBack() {
    wx.switchTab({ url: '/pages/home/home' })
  }
})
