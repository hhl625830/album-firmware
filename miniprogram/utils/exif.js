/**
 * exif.js — 轻量 EXIF 读取（只读三项，不做全量解析）
 *
 * 目的只有三个：
 *   1. 取 `captured_at`（Exif IFD 的 0x9003 DateTimeOriginal，缺失时退回 IFD0 的 0x0132）
 *      —— 上传 ticket 契约里有这个字段，缺了 chat 的「按时间找照片」就没有数据基础
 *   2. 判断原图是否带 GPS IFD（0x8825），用于日志留痕：剥离前有没有、剥离后是否归零
 *   3. 校验产物是否干净：canvas 重编码后 L0 不应再出现任何 APP1/Exif 段
 *
 * 刻意不做的事：
 *   - 不解析 GPS 具体内容（不需要知道坐标，只需要知道「有没有被剥掉」）
 *   - 不解析完整 EXIF（含缩略图，可能上百 KB）。只读文件头 128KB
 *   - 不依赖 EXIF Orientation 做方向归一 —— 用 wx.getImageInfo 的 orientation 更可靠
 *
 * GPS / 设备标识 / 拍摄参数的**实际剥离**发生在 canvas 重编码时（重编码只保留像素），
 * 本模块只负责读取与事后校验。
 */

/** 只读文件头这么多字节；Exif APP1 段几乎总是紧跟在 SOI 之后 */
const HEAD_BYTES = 128 * 1024

function getFs() {
  return wx.getFileSystemManager()
}

function statSize(filePath) {
  return new Promise((resolve) => {
    getFs().stat({
      path: filePath,
      success: (res) => {
        const s = res && res.stats
        resolve(s && typeof s.size === 'number' ? s.size : 0)
      },
      fail: () => resolve(0)
    })
  })
}

function readRange(filePath, position, length) {
  return new Promise((resolve, reject) => {
    getFs().readFile({
      filePath,
      position,
      length,
      success: (res) => resolve(res.data),
      fail: (err) => reject(err)
    })
  })
}

/** 整文件读入 ArrayBuffer，用于算 sha256 */
function readAll(filePath) {
  return new Promise((resolve, reject) => {
    getFs().readFile({
      filePath,
      success: (res) => resolve(res.data),
      fail: (err) => reject(err)
    })
  })
}

function readU16(dv, off, le) {
  return dv.getUint16(off, le)
}

function readU32(dv, off, le) {
  return dv.getUint32(off, le)
}

/** 解析单个 IFD，返回 { tag, type, count, valOff, value } 数组 */
function readIfd(dv, u8, tiffStart, ifdOffset, le) {
  const out = []
  const base = tiffStart + ifdOffset
  if (base < 0 || base + 2 > u8.length) return out
  const count = readU16(dv, base, le)
  if (count > 512) return out // 防御：异常文件

  for (let i = 0; i < count; i++) {
    const e = base + 2 + i * 12
    if (e + 12 > u8.length) break
    out.push({
      tag: readU16(dv, e, le),
      type: readU16(dv, e + 2, le),
      count: readU32(dv, e + 4, le),
      valOff: e + 8,
      value: readU32(dv, e + 8, le)
    })
  }
  return out
}

/** 按 ASCII 读取条目值；count ≤ 4 时值内联在条目里，否则 value 是偏移 */
function readAscii(u8, tiffStart, entry) {
  const size = entry.count
  if (!size || size > 256) return null
  const start = size <= 4 ? entry.valOff : tiffStart + entry.value
  if (start < 0 || start + size > u8.length) return null

  let s = ''
  for (let i = 0; i < size; i++) {
    const c = u8[start + i]
    if (c === 0) break
    s += String.fromCharCode(c)
  }
  return s || null
}

/**
 * EXIF 时间戳转 ISO 8601。
 * 注意：EXIF 2.2 的 DateTimeOriginal 不带时区（2.31 才有 OffsetTimeOriginal），
 * 这里按**手机本地时区**解释后转 UTC。与拍摄地跨时区时会偏移，属于已知取舍。
 */
function exifTimeToIso(raw) {
  if (!raw) return null
  const m = /^(\d{4})[:\-](\d{2})[:\-](\d{2})[ T](\d{2}):(\d{2}):(\d{2})/.exec(String(raw).trim())
  if (!m) return null

  const y = +m[1], mo = +m[2], d = +m[3]
  const hh = +m[4], mi = +m[5], ss = +m[6]
  if (y < 1900 || y > 2200 || mo < 1 || mo > 12 || d < 1 || d > 31) return null
  if (hh > 23 || mi > 59 || ss > 60) return null

  const dt = new Date(y, mo - 1, d, hh, mi, ss, 0)
  if (isNaN(dt.getTime())) return null
  return dt.toISOString()
}

/**
 * 解析一段 JPEG 字节。
 * @returns {{ isJpeg:boolean, hasExif:boolean, hasGps:boolean, orientation:number|null, capturedAt:string|null }}
 */
function parse(buffer) {
  const out = {
    isJpeg: false,
    hasExif: false,
    hasGps: false,
    orientation: null,
    capturedAt: null
  }
  if (!buffer || buffer.byteLength < 4) return out

  const u8 = new Uint8Array(buffer)
  const dv = new DataView(buffer)
  if (u8[0] !== 0xFF || u8[1] !== 0xD8) return out
  out.isJpeg = true

  try {
    // ---- 1. 扫段，定位 APP1/Exif ----
    let tiffStart = -1
    let off = 2
    while (off + 4 <= u8.length) {
      if (u8[off] !== 0xFF) {
        off += 1
        continue
      }
      const marker = u8[off + 1]
      if (marker === 0xFF) {
        off += 1 // 填充
        continue
      }
      // 无长度字段的标记：TEM / RST0-7 / SOI / EOI
      if (marker === 0x01 || (marker >= 0xD0 && marker <= 0xD9)) {
        off += 2
        continue
      }
      if (marker === 0xDA) break // SOS 之后是压缩图像数据，不再有元数据段

      const segLen = dv.getUint16(off + 2)
      if (segLen < 2) break
      const dataStart = off + 4

      if (marker === 0xE1 && dataStart + 6 <= u8.length) {
        const isExif =
          u8[dataStart] === 0x45 && u8[dataStart + 1] === 0x78 &&
          u8[dataStart + 2] === 0x69 && u8[dataStart + 3] === 0x66 &&
          u8[dataStart + 4] === 0x00 && u8[dataStart + 5] === 0x00
        if (isExif) {
          out.hasExif = true
          tiffStart = dataStart + 6
          break
        }
      }
      off = off + 2 + segLen
    }

    if (tiffStart < 0 || tiffStart + 8 > u8.length) return out

    // ---- 2. TIFF 头 ----
    const bom = readU16(dv, tiffStart, true)
    let le
    if (bom === 0x4949) le = true            // "II" 小端
    else if (bom === 0x4D4D) le = false      // "MM" 大端
    else return out
    if (readU16(dv, tiffStart + 2, le) !== 0x002A) return out

    // ---- 3. IFD0 ----
    const ifd0 = readIfd(dv, u8, tiffStart, readU32(dv, tiffStart + 4, le), le)
    let exifIfdOffset = 0
    let dateTime = null

    for (let i = 0; i < ifd0.length; i++) {
      const e = ifd0[i]
      if (e.tag === 0x8825) out.hasGps = true            // GPSInfoIFDPointer
      else if (e.tag === 0x0112) out.orientation = e.value // Orientation (SHORT 内联)
      else if (e.tag === 0x8769) exifIfdOffset = e.value   // ExifIFDPointer
      else if (e.tag === 0x0132) dateTime = readAscii(u8, tiffStart, e)
    }

    // ---- 4. Exif IFD：优先 DateTimeOriginal ----
    let dateOriginal = null
    if (exifIfdOffset) {
      const ifdExif = readIfd(dv, u8, tiffStart, exifIfdOffset, le)
      for (let i = 0; i < ifdExif.length; i++) {
        if (ifdExif[i].tag === 0x9003) {
          dateOriginal = readAscii(u8, tiffStart, ifdExif[i])
          break
        }
      }
    }

    // 两级回退：DateTimeOriginal 优先；它存在但格式非法时仍要退回 IFD0 的 DateTime，
    // 不能因为「读到了一个坏值」就整条时间链断掉
    out.capturedAt = exifTimeToIso(dateOriginal) || exifTimeToIso(dateTime)
    return out
  } catch (e) {
    // 异常 EXIF 一律按「没读到」处理，绝不因为元数据有问题就阻断上传
    return out
  }
}

/** 读文件头并解析。文件不存在 / 非 JPEG / 无 EXIF 都返回可用的空结果，不抛错 */
async function readExif(filePath) {
  const empty = {
    isJpeg: false,
    hasExif: false,
    hasGps: false,
    orientation: null,
    capturedAt: null
  }
  try {
    const size = await statSize(filePath)
    if (!size) return empty
    const head = await readRange(filePath, 0, Math.min(size, HEAD_BYTES))
    return parse(head)
  } catch (e) {
    return empty
  }
}

module.exports = {
  HEAD_BYTES,
  parse,
  readExif,
  readAll,
  statSize
}
