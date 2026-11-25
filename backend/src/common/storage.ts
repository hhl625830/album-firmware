/**
 * storage.ts — 对象存储（本期驱动：local）
 *
 * 契约与 COS/S3 对齐，换云只需要换这一个文件：
 *   - 预签名 PUT：URL 自带过期与签名，**要求带票面下发的 Content-Type**（签名里含它）
 *   - 响应回 ETag（单段上传即 MD5），原样回填 confirm
 *   - 预签名 GET：短时效（≤15min），设备与列表都用它取图
 *
 * 把 Content-Type 签进签名是有意的：小程序若用 wx.request 默认的 application/json 发二进制，
 * 会在这里直接 403，而不是悄悄把图片写成 JSON 文本再让 confirm 通过。
 */
import { createHash, createHmac, timingSafeEqual } from 'node:crypto'
import fs from 'node:fs'
import path from 'node:path'
import { forbidden, notFound } from './http'

export interface PutTicket {
  layer: string
  url: string
  expires_in: number
  headers: Record<string, string>
}

export interface ObjectMeta {
  exists: boolean
  etag: string | null
  bytes: number
}

export const LAYERS = ['L0', 'L1', 'L2'] as const
export type Layer = (typeof LAYERS)[number]

export function isLayer(v: unknown): v is Layer {
  return typeof v === 'string' && (LAYERS as readonly string[]).includes(v)
}

/** 本地存储驱动是否可用。发布入口（dev/ota）据此决定开不开 */
export function storageEnabled(): boolean {
  return (process.env.STORAGE_DRIVER || 'local') === 'local' &&
    String(process.env.DISABLE_DEV_STORAGE) !== 'true'
}

/**
 * 对象 URL 的签名密钥。
 *
 * 生产环境**不允许**回退到 JWT_SECRET：那把密钥同时签会话令牌，一次会话密钥泄露
 * 就等于全量照片可读可覆盖、固件包可被替换。启动期 config.ts 已经拦了这条，
 * 这里再抛一次是为了防止有人绕过体检单独 new StorageService（测试、脚本）。
 */
const secret = () => {
  const own = process.env.STORAGE_SECRET
  if (own) return own
  if (process.env.NODE_ENV === 'production') {
    throw new Error('STORAGE_SECRET 未配置：生产环境不允许回退到 JWT_SECRET 签对象 URL')
  }
  return process.env.JWT_SECRET || 'dev-secret-change-me'
}
const publicBase = () => (process.env.PUBLIC_BASE || `http://127.0.0.1:${process.env.PORT || 8000}`).replace(/\/$/, '')
const ttlDefault = () => Number(process.env.PUT_TTL_S || 900)

function sign(op: 'put' | 'get', key: string, exp: number, contentType: string): string {
  return createHmac('sha256', secret()).update(`${op}\n${key}\n${exp}\n${contentType}`).digest('hex')
}

function safeEqual(a: string, b: string): boolean {
  const ba = Buffer.from(a)
  const bb = Buffer.from(b)
  return ba.length === bb.length && timingSafeEqual(ba, bb)
}

export class StorageService {
  private readonly root = process.env.STORAGE_DIR || path.resolve(__dirname, '../../var/objects')

  mode(): string {
    const m = process.env.STORAGE_DRIVER || 'local'
    if (m !== 'local') {
      // 不写一份没跑过的 S3 实现充数：驱动一换，签名/ETag 口径必须与云厂商对齐后单独验
      throw new Error(`STORAGE_DRIVER=${m} 未实现，本期只有 local（见 storage.ts 头注释）`)
    }
    return m
  }

  /** 对象键：按户隔离，asset 变但层名固定，便于人工排查 */
  keyOf(householdId: string, assetId: string, layer: Layer): string {
    return `h/${householdId}/${assetId}/${layer}.jpg`
  }

  presignPut(key: string, contentType: string, ttlS = ttlDefault()): PutTicket['url'] {
    const exp = Date.now() + ttlS * 1000
    const sig = sign('put', key, exp, contentType)
    return `${publicBase()}/dev/storage?op=put&key=${encodeURIComponent(key)}&exp=${exp}&sig=${sig}`
  }

  presignGet(key: string, ttlS = 900): string {
    const exp = Date.now() + ttlS * 1000
    const sig = sign('get', key, exp, '')
    return `${publicBase()}/dev/storage?op=get&key=${encodeURIComponent(key)}&exp=${exp}&ct=&sig=${sig}`
  }

  /**
   * PUT 入口：签名与 **请求头实际的 Content-Type** 比对后落盘，回 ETag。
   * 签名里签的是票面下发的类型（image/jpeg），这里必须用真实请求头校验 ——
   * 否则小程序用默认 application/json 发二进制也能过，图片会变成一段 JSON 文本。
   */
  write(key: string, exp: string, contentType: string, sig: string, body: Buffer): { etag: string; bytes: number } {
    const expNum = Number(exp)
    if (!Number.isFinite(expNum) || expNum < Date.now()) throw forbidden('URL_EXPIRED', '上传地址已过期')
    const actual = String(contentType || '').split(';')[0].trim().toLowerCase()
    if (!sig || !safeEqual(sign('put', key, expNum, actual), sig)) {
      throw forbidden('SIGNATURE_MISMATCH', '上传签名不匹配（Content-Type 必须与票面一致）')
    }
    if (!body || body.length === 0) throw forbidden('EMPTY_BODY', '空对象')

    const file = this.localPath(key)
    fs.mkdirSync(path.dirname(file), { recursive: true })
    fs.writeFileSync(file, body)
    return { etag: '"' + createHash('md5').update(body).digest('hex') + '"', bytes: body.length }
  }

  read(key: string, exp: string, sig: string): Buffer {
    const expNum = Number(exp)
    if (!Number.isFinite(expNum) || expNum < Date.now()) throw forbidden('URL_EXPIRED', '下载地址已过期')
    if (!sig || !safeEqual(sign('get', key, expNum, ''), sig)) {
      throw forbidden('SIGNATURE_MISMATCH', '下载签名不匹配')
    }
    const file = this.localPath(key)
    if (!fs.existsSync(file)) throw notFound('OBJECT_NOT_FOUND', '对象不存在')
    return fs.readFileSync(file)
  }

  /**
   * 服务端内部直读对象字节（**免签名**），只供 label worker 读 L0 去标识化副本。
   *
   * 外部一律走 presignGet + read(key, exp, sig)：那道签名是公网边界。
   * 这里不签名是因为调用方是同进程、且 key 来自数据库 `layers.L0.key`
   * （服务端自己写入的确定性键），localPath 仍会挡 `../` 穿越。
   * 绝不用它去读 L1/L2 或任何原图路径 —— worker 的 claim SQL 只取 L0.key。
   */
  readByKey(key: string): Buffer {
    const file = this.localPath(key)
    if (!fs.existsSync(file)) throw notFound('OBJECT_NOT_FOUND', '对象不存在')
    return fs.readFileSync(file)
  }

  head(key: string): ObjectMeta {
    const file = this.localPath(key)
    if (!fs.existsSync(file)) return { exists: false, etag: null, bytes: 0 }
    const buf = fs.readFileSync(file)
    return {
      exists: true,
      etag: '"' + createHash('md5').update(buf).digest('hex') + '"',
      bytes: buf.length
    }
  }

  /**
   * 发布前校验用：直接读对象算 sha256，不走预签名。
   *
   * 为什么不用 head() 的 ETag：ETag 是 MD5（单段上传），而清单契约给的是 sha256 ——
   * 两者不是一回事，拿 MD5 去比 sha256 只会得到一个永远不等的结论。
   * 换 S3/COS 时这里改成读 x-amz-checksum-sha256（上传时就要声明），别退回 ETag。
   */
  digest(key: string): { exists: boolean; bytes: number; sha256: string | null } {
    const file = this.localPath(key)
    if (!fs.existsSync(file)) return { exists: false, bytes: 0, sha256: null }
    const buf = fs.readFileSync(file)
    return { exists: true, bytes: buf.length, sha256: createHash('sha256').update(buf).digest('hex') }
  }

  /**
   * 物理删除对象。**幂等**：对象本来就不在也算成功。
   *
   * 为什么返回 boolean 而不是抛异常：调用方是「用户点删除」这条**已经成功**的路径 ——
   * 记录已经打上 deleted_at、队列也作废了，这时候因为一次 unlink 失败回 500，
   * 用户会看到「删除失败」却再也删不掉（第二次进来是 404）。删不掉就留给 GC 重试。
   */
  remove(key: string): boolean {
    const file = this.localPath(key)
    try {
      fs.unlinkSync(file)
      return true
    } catch (e: any) {
      if (e?.code === 'ENOENT') return false
      throw e
    }
  }

  /**
   * 删掉一个资产的整组对象（三层），返回删掉的数量与失败的 key。
   *
   * 认 `layers[layer].key`，缺失时按 `keyOf()` 推：上传到一半（未 confirm）就被删的资产
   * `layers` 是 `{}`，但对象可能已经 PUT 上去了 —— 只按记录删会留下永远没人认领的孤儿。
   * 单个失败不中断（少删一层也比一层不删强），把失败 key 交回调用方记日志、留待重试。
   */
  removeAsset(householdId: string, assetId: string, layers: any): { removed: number; failed: string[] } {
    let removed = 0
    const failed: string[] = []
    for (const layer of LAYERS) {
      const key = layers?.[layer]?.key || this.keyOf(householdId, assetId, layer)
      try {
        if (this.remove(key)) removed++
      } catch {
        failed.push(key)
      }
    }
    return { removed, failed }
  }

  /** 只允许写到 storage root 内，防 `../` 穿越 */
  private localPath(key: string): string {
    const root = path.resolve(this.root)
    const file = path.resolve(root, key)
    if (file !== root && !file.startsWith(root + path.sep)) throw forbidden('BAD_KEY', '非法对象键')
    return file
  }
}
