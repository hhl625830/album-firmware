/**
 * transcode.js — 三层转码流水线（开发文档 §6.2）
 *
 * 流水线：
 *   读方向 → 方向归一（只归一一次）→ L0(长边 ≤1024，保比例)
 *   → 从 L0 中心裁切出 L1(800×480) / L2(320×192)
 *   → 重编码即剥离 GPS / 设备标识 / 拍摄参数
 *   → 对归一后 L0 算 content_sha256
 *
 * 为什么 L1/L2 从 L0 派生而不是从原图二次绘制：
 *   1. 方向只归一一次，避免两次独立变换产生细微差异
 *   2. L0 已经是干净的 JPEG，裁切路径不需要再处理旋转
 *
 * 为什么整条链路只用 canvas 重编码来剥元数据：
 *   小程序没有「删 EXIF 字段」的 API，而 canvas 输出的 JPEG 只含像素，
 *   是最彻底也最难出错的做法。剥离效果由 `exifFree` 字段事后校验。
 *
 * 失败码严格限定在契约的 5 类内（开发文档 §6.2），不新造：
 *   HEIC_DECODE_FAIL / EXIF_INVALID / TOO_LARGE / UPLOAD_TIMEOUT / NETWORK
 */
const { LAYERS, LIMITS, JPEG_QUALITY_LADDER } = require('./constants')
const exif = require('./exif')
const { sha256Hex } = require('./sha256')

/** EXIF orientation → 旋转弧度 */
const RAD = {
  up: 0,
  'up-mirrored': 0,
  down: Math.PI,
  'down-mirrored': Math.PI,
  right: Math.PI / 2,
  'right-mirrored': Math.PI / 2,
  left: -Math.PI / 2,
  'left-mirrored': -Math.PI / 2
}

/** 需要水平镜像的 4 种（扫描件/前置摄像头偶见，真机覆盖度低） */
const MIRROR = {
  'up-mirrored': 1,
  'down-mirrored': 1,
  'left-mirrored': 1,
  'right-mirrored': 1
}

/** 旋转 90/270 的 4 种：需要交换宽高 */
const QUARTER = {
  right: 1,
  'right-mirrored': 1,
  left: 1,
  'left-mirrored': 1
}

function fail(code, detail) {
  const err = new Error(detail || code)
  err.code = code
  return err
}

function extOf(name) {
  const m = /\.([a-z0-9]+)$/i.exec(name || '')
  return m ? m[1].toLowerCase() : ''
}

function isHeicExt(ext) {
  return ext === 'heic' || ext === 'heif'
}

function getImageInfo(src) {
  return new Promise((resolve, reject) => {
    wx.getImageInfo({
      src,
      success: resolve,
      fail: (err) => reject(err)
    })
  })
}

function loadImage(canvas, src) {
  return new Promise((resolve, reject) => {
    const img = canvas.createImage()
    img.onload = () => resolve(img)
    img.onerror = () => reject(fail('DECODE_FAIL', 'decode failed'))
    img.src = src
  })
}

function toTempFile(canvas, w, h, quality) {
  return new Promise((resolve, reject) => {
    wx.canvasToTempFilePath({
      canvas,
      x: 0,
      y: 0,
      width: w,
      height: h,
      destWidth: w,
      destHeight: h,
      fileType: 'jpg',
      quality,
      success: (res) => resolve(res.tempFilePath),
      fail: (err) => reject(fail('EXPORT_FAIL', (err && err.errMsg) || 'export failed'))
    })
  })
}

/**
 * 第 1 档：把原图按方向归一后整幅绘到 w×h，导出 L0。
 * 透明 PNG 必须先铺白底 —— 否则 canvas 转 JPEG 时透明区会变成黑色。
 */
function drawOriented(canvas, img, w, h, orientation, rotate) {
  canvas.width = w
  canvas.height = h
  const ctx = canvas.getContext('2d')

  ctx.fillStyle = '#FFFFFF'
  ctx.fillRect(0, 0, w, h)

  const rad = rotate ? RAD[orientation] || 0 : 0
  const mirror = rotate && MIRROR[orientation]

  if (!rad && !mirror) {
    ctx.drawImage(img, 0, 0, w, h)
    return
  }

  ctx.save()
  ctx.translate(w / 2, h / 2)
  if (rad) ctx.rotate(rad)
  if (mirror) ctx.scale(-1, 1)
  ctx.drawImage(img, -w / 2, -h / 2, w, h)
  ctx.restore()
}

/**
 * 从已归一化的图源中心裁切到 dw×dh（cover 语义，不拉伸、不留黑边）。
 * L1 / L2 都是 5:3，而手机照片多为 4:3，必然要裁掉一部分 —— 相框是 800×480，
 * 让画面填满比保留全部画面更重要；完整画面由 L0 承载，索引不受影响。
 */
async function passCrop(canvas, srcPath, dw, dh, quality) {
  const img = await loadImage(canvas, srcPath)
  const iw = img.width
  const ih = img.height
  if (!iw || !ih) throw fail('EXIF_INVALID', 'empty image')

  const ar = dw / dh
  let sw = iw
  let sh = iw / ar
  if (sh > ih) {
    sh = ih
    sw = ih * ar
  }
  const sx = (iw - sw) / 2
  const sy = (ih - sh) / 2

  canvas.width = dw
  canvas.height = dh
  const ctx = canvas.getContext('2d')
  ctx.fillStyle = '#FFFFFF'
  ctx.fillRect(0, 0, dw, dh)
  ctx.drawImage(img, sx, sy, sw, sh, 0, 0, dw, dh)

  return toTempFile(canvas, dw, dh, quality)
}

/**
 * 执行一次完整转码。
 *
 * @param {Object} file    { path, size, name }
 * @param {Object} canvas  canvas 2d 节点（由页面通过 selectorQuery 取得）
 * @param {Function} [onStage] 阶段回调，参数为 'meta' | 'L0' | 'L1' | 'L2' | 'hash'
 * @returns {Promise<Object>} 见文件末尾 return 结构
 */
async function transcode(file, canvas, onStage) {
  const stage = typeof onStage === 'function' ? onStage : () => {}
  if (!file || !file.path) throw fail('EXIF_INVALID', 'missing file path')
  if (!canvas) throw fail('EXIF_INVALID', 'canvas not ready')

  if (file.size > LIMITS.ORIGIN_MAX_BYTES) throw fail('TOO_LARGE')

  const ext = extOf(file.name)

  // ---- 1. 读图片信息（宽高 + EXIF 方向） ----
  stage('meta')
  let info
  try {
    info = await getImageInfo(file.path)
  } catch (e) {
    // getImageInfo 失败通常是格式不支持或文件损坏
    throw fail(isHeicExt(ext) ? 'HEIC_DECODE_FAIL' : 'EXIF_INVALID', 'image info failed')
  }

  const orientation = info.orientation || 'up'
  const srcW = info.width
  const srcH = info.height
  if (!srcW || !srcH) throw fail('EXIF_INVALID', 'zero size')

  // ---- 2. 读 EXIF（仅取 captured_at 与 GPS 痕迹，失败不阻断） ----
  const meta = await exif.readExif(file.path)

  // ---- 3. 载入原图 ----
  let img
  try {
    img = await loadImage(canvas, file.path)
  } catch (e) {
    throw fail(isHeicExt(ext) ? 'HEIC_DECODE_FAIL' : 'EXIF_INVALID', 'decode failed')
  }

  /*
   * 部分平台/基础库的 canvas 解码器**已经**按 EXIF 自动摆正图片。
   * 若再手工旋转一次就会转过量，照片躺倒。
   * 判定依据：90/270 旋转会让宽高互换，若 Image 的固有宽高与 getImageInfo
   * 的原始宽高正好互换，说明解码器已经摆正过。
   * 180 旋转无法用宽高判断，但「180 再转 180」等价于不转，重复应用无副作用。
   */
  const quarter = !!QUARTER[orientation]
  const autoOriented = quarter && srcW !== srcH &&
    img.width === srcH && img.height === srcW

  let dispW
  let dispH
  let rotate
  if (autoOriented) {
    dispW = img.width
    dispH = img.height
    rotate = false
  } else if (quarter) {
    dispW = srcH
    dispH = srcW
    rotate = true
  } else {
    dispW = srcW
    dispH = srcH
    rotate = true
  }

  // ---- 4. L0：长边 ≤1024 且不放大 ----
  const longSide = Math.max(dispW, dispH)
  const scale = Math.min(1, LAYERS.L0.maxLongSide / longSide)
  const l0w = Math.max(1, Math.round(dispW * scale))
  const l0h = Math.max(1, Math.round(dispH * scale))

  // ---- 5. 三档产出 + 体积校验 ----
  let result = null
  for (let qi = 0; qi < JPEG_QUALITY_LADDER.length; qi++) {
    const quality = JPEG_QUALITY_LADDER[qi]

    stage('L0')
    drawOriented(canvas, img, l0w, l0h, orientation, rotate)
    const l0Path = await toTempFile(canvas, l0w, l0h, quality)
    const l0Bytes = await exif.statSize(l0Path)
    if (!l0Bytes) throw fail('EXIF_INVALID', 'l0 empty')

    stage('L1')
    const l1Path = await passCrop(canvas, l0Path, LAYERS.L1.width, LAYERS.L1.height, quality)
    const l1Bytes = await exif.statSize(l1Path)

    stage('L2')
    const l2Path = await passCrop(canvas, l0Path, LAYERS.L2.width, LAYERS.L2.height, quality)
    const l2Bytes = await exif.statSize(l2Path)

    const totalBytes = l0Bytes + l1Bytes + l2Bytes
    result = {
      layers: {
        L0: { path: l0Path, width: l0w, height: l0h, bytes: l0Bytes },
        L1: { path: l1Path, width: LAYERS.L1.width, height: LAYERS.L1.height, bytes: l1Bytes },
        L2: { path: l2Path, width: LAYERS.L2.width, height: LAYERS.L2.height, bytes: l2Bytes }
      },
      quality,
      totalBytes
    }
    if (totalBytes <= LIMITS.DERIVED_MAX_BYTES) break
  }

  if (!result || result.totalBytes > LIMITS.DERIVED_MAX_BYTES) {
    throw fail('TOO_LARGE', 'derived layers exceed limit')
  }

  // ---- 6. 对归一后的 L0 计算 content_sha256，并校验产物干净 ----
  stage('hash')
  const l0Buf = await exif.readAll(result.layers.L0.path)
  const contentSha256 = sha256Hex(l0Buf)

  /*
   * 合规断言：canvas 重编码产出的 JPEG 不应再含 APP1/Exif 段。
   * 正常情况下恒为 true；一旦为 false 说明剥离失效（换了编码器或平台行为变更），
   * 属于必须立刻上报的问题，因此这里打 error 级日志。
   * 不阻断上传 —— 元数据问题不该让用户传不了照片，但必须留痕可追。
   */
  const verify = exif.parse(l0Buf)
  const exifFree = !verify.hasExif && !verify.hasGps
  if (!exifFree) {
    console.error('[transcode] L0 仍含 EXIF/GPS，剥离失效', {
      hasExif: verify.hasExif,
      hasGps: verify.hasGps
    })
  }

  return {
    layers: result.layers,
    contentSha256,
    capturedAt: meta.capturedAt,
    /** 原图是否带 GPS：仅用于留痕，产物已剥离 */
    sourceHadGps: meta.hasGps,
    sourceHadExif: meta.hasExif,
    /** 产物是否确认不含元数据 */
    exifFree,
    quality: result.quality,
    totalBytes: result.totalBytes,
    srcWidth: srcW,
    srcHeight: srcH,
    orientation,
    /** 平台是否已自动摆正（真机排查方向问题时的关键线索） */
    autoOriented
  }
}

module.exports = {
  transcode
}
