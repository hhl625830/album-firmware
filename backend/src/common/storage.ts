/**
 * storage.ts — 对象存储（驱动：local / cos）
 *
 * 契约与 COS/S3 对齐，换云只需要换这一个文件：
 *   - 预签名 PUT：URL 自带过期与签名，**要求带票面下发的 Content-Type**（签名里含它）
 *   - 响应回 ETag（单段上传即 MD5），原样回填 confirm
 *   - 预签名 GET：短时效（≤15min），设备与列表都用它取图
 *
 * 把 Content-Type 签进签名是有意的：小程序若用 wx.request 默认的 application/json 发二进制，
 * 会在这里直接 403，而不是悄悄把图片写成 JSON 文本再让 confirm 通过。
 *
 * 【云托管迁移的铁律】sign() 的公式 `op\nkey\nexp\ncontentType` **逐字节不变**，host 不参与签名。
 * 这是 callContainer 换 host 后签名仍成立的唯一前提；presignPutPath() 与 presignPut()
 * 必须共用同一次 exp/sig 计算，否则票面 URL 与容器相对路径会差几秒导致 403。
 *
 * local 与 cos 两条分支的校验语义一致；local 仍**同步**返回，cos 分支返回 Promise。
 * 所有对外方法用 `T | Promise<T>` 声明，调用方一律 `await`（对同步值 await 是恒等操作），
 * 这样 local 的行为逐字节不变，同时 COS SDK 的异步 IO 有地方落。
 */
import { createHash, createHmac, timingSafeEqual } from 'node:crypto'
import fs from 'node:fs'
import path from 'node:path'
import COS from 'cos-nodejs-sdk-v5'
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

/**
 * 签名公式。**不许改**：host 不在其中，callContainer 借私有链路换 host 后仍然有效。
 * 导出仅为单测锁死逐字节输出，不参与任何业务逻辑。
 */
export function sign(op: 'put' | 'get', key: string, exp: number, contentType: string): string {
  return createHmac('sha256', secret()).update(`${op}\n${key}\n${exp}\n${contentType}`).digest('hex')
}

function safeEqual(a: string, b: string): boolean {
  const ba = Buffer.from(a)
  const bb = Buffer.from(b)
  return ba.length === bb.length && timingSafeEqual(ba, bb)
}

/** COS 的 ETag 可能带引号也可能不带，confirm 统一按带引号的 MD5 比 */
function quotedEtag(v: unknown): string | null {
  const s = String(v || '')
  if (!s) return null
  return s.charAt(0) === '"' ? s : '"' + s + '"'
}

/** COS 404 有两种形态：HTTP statusCode=404 或错误码 NoSuchKey */
function isCosNotFound(err: any): boolean {
  return Number(err?.statusCode) === 404 || String(err?.code || '') === 'NoSuchKey'
}

function cosFailure(action: string, err: any): Error {
  const detail = (err && (err.message || err.code)) || 'unknown error'
  return new Error(`COS ${action} 失败：${detail}`)
}

export class StorageService {
  private readonly root = process.env.STORAGE_DIR || path.resolve(__dirname, '../../var/objects')
  private cosClient: COS | null = null
  private cosBucket = ''
  private cosRegion = ''
  /** 同一把票只算一次 exp/sig：presignPut() 与 presignPutPath() 必须逐字节一致 */
  private putCache = new Map<string, { exp: number; sig: string; issuedAt: number }>()

  mode(): string {
    const m = process.env.STORAGE_DRIVER || 'local'
    if (m !== 'local' && m !== 'cos') {
      throw new Error(`STORAGE_DRIVER=${m} 未实现，本期支持 local 与 cos（见 storage.ts 头注释）`)
    }
    return m
  }

  /** 内部驱动判断：不调用 mode()，避免无效驱动在 IO 路径上抛到 500 */
  private isCos(): boolean {
    return (process.env.STORAGE_DRIVER || 'local') === 'cos'
  }

  /** 懒加载 COS SDK：local 驱动下不需要凭据，也不该在模块加载时建连接 */
  private client(): COS {
    if (this.cosClient) return this.cosClient
    const bucket = String(process.env.COS_BUCKET || '')
    const region = String(process.env.COS_REGION || '')
    const secretId = String(process.env.COS_SECRET_ID || '')
    const secretKey = String(process.env.COS_SECRET_KEY || '')
    if (!bucket || !region || !secretId || !secretKey) {
      throw new Error(
        'STORAGE_DRIVER=cos 需要 COS_BUCKET / COS_REGION / COS_SECRET_ID / COS_SECRET_KEY 四项配置'
      )
    }
    this.cosClient = new COS({ SecretId: secretId, SecretKey: secretKey })
    this.cosBucket = bucket
    this.cosRegion = region
    return this.cosClient
  }

  /** 对象键校验：COS 没有 localPath 的落盘边界，这里挡住绝对路径与 `..` 穿越 */
  private cosKey(key: string): string {
    const k = String(key || '')
    if (!k || k.charAt(0) === '/' || k.indexOf('\\') >= 0) throw forbidden('BAD_KEY', '非法对象键')
    const parts = k.split('/')
    if (parts.some((p) => p === '' || p === '.' || p === '..')) {
      throw forbidden('BAD_KEY', '非法对象键')
    }
    return k
  }

  private cosTarget(key: string) {
    return { Bucket: this.cosBucket, Region: this.cosRegion, Key: this.cosKey(key) }
  }

  /** COS PUT：单段上传，ETag 即 MD5，与 local 分支口径一致 */
  private async cosPut(key: string, body: Buffer, contentType: string): Promise<{ etag: string; bytes: number }> {
    const sdk = this.client()
    let etag = ''
    try {
      const res = await sdk.putObject(Object.assign({}, this.cosTarget(key), {
        Body: body,
        ContentLength: body.length,
        ContentType: contentType
      }))
      etag = quotedEtag(res.ETag) || ''
    } catch (err: any) {
      throw cosFailure('putObject', err)
    }
    // confirm 拿这个 ETag 与 head() 的 COS ETag 比：优先用 COS 回的，兜底才是本地 MD5
    return {
      etag: etag || '"' + createHash('md5').update(body).digest('hex') + '"',
      bytes: body.length
    }
  }

  private async cosGet(key: string): Promise<Buffer> {
    const sdk = this.client()
    try {
      const res = await sdk.getObject(this.cosTarget(key))
      return Buffer.isBuffer(res.Body) ? res.Body : Buffer.from(res.Body || '')
    } catch (err: any) {
      if (isCosNotFound(err)) throw notFound('OBJECT_NOT_FOUND', '对象不存在')
      throw cosFailure('getObject', err)
    }
  }

  private async cosHead(key: string): Promise<ObjectMeta> {
    const sdk = this.client()
    try {
      const res = await sdk.headObject(this.cosTarget(key))
      return {
        exists: true,
        etag: quotedEtag(res.ETag),
        bytes: Number((res as any).ContentLength || 0)
      }
    } catch (err: any) {
      if (isCosNotFound(err)) return { exists: false, etag: null, bytes: 0 }
      throw cosFailure('headObject', err)
    }
  }

  private async cosDelete(key: string): Promise<boolean> {
    const sdk = this.client()
    try {
      await sdk.deleteObject(this.cosTarget(key))
      return true
    } catch (err: any) {
      if (isCosNotFound(err)) return false
      throw cosFailure('deleteObject', err)
    }
  }

  /** 对象键：按户隔离，asset 变但层名固定，便于人工排查 */
  keyOf(householdId: string, assetId: string, layer: Layer): string {
    return `h/${householdId}/${assetId}/${layer}.jpg`
  }

  /**
   * 一次算 exp/sig，供 presignPut 与 presignPutPath 共用。
   *
   * 两条复用窗口，缺一不可：
   *   1. 同一次发票（微秒级）：upload.service 先取 url、再取 container_path，必须命中同一
   *      exp/sig，否则 callContainer 那条会 403。这个窗口与 TTL 长度无关（短 TTL 也成立）。
   *   2. 常规复用：票还剩 >60s 时才沿用，避免换票/续传拿到一张「expires_in 写着 900s、
   *      实际只剩几秒」的旧票（key 由 householdId+assetId+layer 确定性拼出，换票时不变）。
   *      临近到期一律重签，让票面剩余时间与 expires_in 重新对齐。
   */
  private putParams(key: string, contentType: string, ttlS: number): { exp: number; sig: string } {
    const cacheKey = `${ttlS}|${contentType}|${key}`
    const now = Date.now()
    const hit = this.putCache.get(cacheKey)
    if (hit && (now - hit.issuedAt < 1000 || hit.exp > now + 60_000)) return hit
    const exp = now + ttlS * 1000
    const params = { exp, sig: sign('put', key, exp, contentType), issuedAt: now }
    this.putCache.set(cacheKey, params)
    if (this.putCache.size > 1024) {
      for (const [k, v] of this.putCache) {
        if (v.exp <= now) this.putCache.delete(k)
      }
    }
    return params
  }

  presignPut(key: string, contentType: string, ttlS = ttlDefault()): PutTicket['url'] {
    // 同一个相对路径直接拼 host：确保票面 url 与 container_path 的 exp/sig 逐字节一致
    return publicBase() + this.presignPutPath(key, contentType, ttlS)
  }

  /**
   * callContainer 用的相对路径。key/exp/sig 与 presignPut() 完全同源；
   * 不编码 host（host 不签名），也不二次编码 query —— 客户端原样传给 path。
   */
  presignPutPath(key: string, contentType: string, ttlS = ttlDefault()): string {
    const { exp, sig } = this.putParams(key, contentType, ttlS)
    return `/dev/storage?op=put&key=${encodeURIComponent(key)}&exp=${exp}&sig=${sig}`
  }

  presignGet(key: string, ttlS = 900): string {
    const exp = Date.now() + ttlS * 1000
    const sig = sign('get', key, exp, '')
    return `${publicBase()}/dev/storage?op=get&key=${encodeURIComponent(key)}&exp=${exp}&ct=&sig=${sig}`
  }

  /**
   * PUT 入口：签名与 **请求头实际的 Content-Type** 比对后写入，回 ETag。
   * 签名里签的是票面下发的类型（image/jpeg），这里必须用真实请求头校验 ——
   * 否则小程序用默认 application/json 发二进制也能过，图片会变成一段 JSON 文本。
   */
  write(
    key: string,
    exp: string,
    contentType: string,
    sig: string,
    body: Buffer
  ): { etag: string; bytes: number } | Promise<{ etag: string; bytes: number }> {
    const expNum = Number(exp)
    if (!Number.isFinite(expNum) || expNum < Date.now()) throw forbidden('URL_EXPIRED', '上传地址已过期')
    const actual = String(contentType || '').split(';')[0].trim().toLowerCase()
    if (!sig || !safeEqual(sign('put', key, expNum, actual), sig)) {
      throw forbidden('SIGNATURE_MISMATCH', '上传签名不匹配（Content-Type 必须与票面一致）')
    }
    if (!body || body.length === 0) throw forbidden('EMPTY_BODY', '空对象')

    if (this.isCos()) return this.cosPut(key, body, actual)
    const file = this.localPath(key)
    fs.mkdirSync(path.dirname(file), { recursive: true })
    fs.writeFileSync(file, body)
    return { etag: '"' + createHash('md5').update(body).digest('hex') + '"', bytes: body.length }
  }

  read(key: string, exp: string, sig: string): Buffer | Promise<Buffer> {
    const expNum = Number(exp)
    if (!Number.isFinite(expNum) || expNum < Date.now()) throw forbidden('URL_EXPIRED', '下载地址已过期')
    if (!sig || !safeEqual(sign('get', key, expNum, ''), sig)) {
      throw forbidden('SIGNATURE_MISMATCH', '下载签名不匹配')
    }
    if (this.isCos()) return this.cosGet(key)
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
  readByKey(key: string): Buffer | Promise<Buffer> {
    if (this.isCos()) return this.cosGet(key)
    const file = this.localPath(key)
    if (!fs.existsSync(file)) throw notFound('OBJECT_NOT_FOUND', '对象不存在')
    return fs.readFileSync(file)
  }

  head(key: string): ObjectMeta | Promise<ObjectMeta> {
    if (this.isCos()) return this.cosHead(key)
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
   * COS 分支同样把字节读回来算 sha256（对象量级很小），不拿 ETag 冒充。
   */
  digest(key: string): { exists: boolean; bytes: number; sha256: string | null } |
    Promise<{ exists: boolean; bytes: number; sha256: string | null }> {
    if (this.isCos()) {
      return this.cosGet(key).then(
        (buf) => ({ exists: true, bytes: buf.length, sha256: createHash('sha256').update(buf).digest('hex') }),
        (err: any) => {
          if (String(err?.code) === 'OBJECT_NOT_FOUND') return { exists: false, bytes: 0, sha256: null }
          throw err
        }
      )
    }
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
  remove(key: string): boolean | Promise<boolean> {
    if (this.isCos()) return this.cosDelete(key)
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
  removeAsset(
    householdId: string,
    assetId: string,
    layers: any
  ): { removed: number; failed: string[] } | Promise<{ removed: number; failed: string[] }> {
    const keys = LAYERS.map((layer) => layers?.[layer]?.key || this.keyOf(householdId, assetId, layer))
    if (this.isCos()) {
      return (async () => {
        let removed = 0
        const failed: string[] = []
        for (const key of keys) {
          try {
            if (await this.remove(key)) removed++
          } catch {
            failed.push(key)
          }
        }
        return { removed, failed }
      })()
    }
    let removed = 0
    const failed: string[] = []
    for (const key of keys) {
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
