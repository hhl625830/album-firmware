/**
 * upload.service.ts — 申请三层预签名 PUT
 *
 * 去重口径（开发文档 §4.3 + 小程序档案缺口 2）：
 *   已验证过同样 content_sha256 → deduped:true，不建资产、不下发 puts、不走 confirm
 *   只有一张没 confirm 的旧票   → **复用同一个 asset_id** 重新发票，
 *                                否则每次换票都生一个新 asset，留下一堆孤儿
 */
import { Injectable } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { checkMediaType, checkPhash } from '../asset/asset.service'
import { Db } from '../common/db'
import type { QueryFn } from '../common/db'
import { badRequest, forbidden } from '../common/http'
import { LAYERS, Layer, StorageService, isLayer } from '../common/storage'
import { placeWritable, resolveIndexPolicy } from '../privacy/place-index.policy'

const PUT_TTL_S = Number(process.env.PUT_TTL_S || 900)
const LAYER_SPEC: Record<Layer, { width: number; height: number }> = {
  L0: { width: 0, height: 0 }, // L0 保原始比例，尺寸由客户端按实际填
  L1: { width: 800, height: 480 },
  L2: { width: 320, height: 192 }
}

export interface PlaceInput {
  name: string
  city: string
  district: string
  /** exif = 自动逆地理；manual = iOS 无 EXIF 时用户批量补录 */
  source: 'exif' | 'manual'
}

export interface TicketInput {
  filename: string | null
  content_sha256: string
  bytes: number
  captured_at: string | null
  layers: { layer: Layer; width: number; height: number }[]
  /** A02 可选格式标注：只有归一后产物的 MIME，不影响 L0/L1/L2 定义 */
  media_type?: string | null
  /** A02 可选 64bit dHash（16 位 hex），由手机端对归一后的 L0 计算 */
  perceptual_hash?: string | null
  /** V1.6 可选粗地名；禁止坐标，只接受 EXIF 逆地理文本 */
  place?: unknown
  /**
   * V1.8 P1-3 可选：解释 `captured_at` 所用的本地时区偏移（分钟，东正西负，UTC±14h）。
   * 缺失时**不写键**，保持老请求体逐字节等价；存在时必须是 -840..840 的整数。
   */
  captured_at_offset_min?: number
  /**
   * V1.7 P0-3：客户端从 GET /v1/households/privacy 拿到的清空水位。
   * 缺失（老客户端）= 只看服务端 enabled；不相等 = 本次 place 被丢弃（200 + place_ignored）。
   */
  client_epoch?: number | null
}

const PLACE_FIELD_MAX = 32

/**
 * V1.6 粗地名校验：只允许 name/city/district 三个文本字段。
 * 显式拒绝 lat/lng/latitude/longitude —— 坐标不落库是产品硬边界。
 */
export function checkPlace(raw: unknown): PlaceInput | null {
  if (raw === null || raw === undefined) return null
  if (typeof raw !== 'object' || Array.isArray(raw)) {
    throw badRequest('INVALID_ARGUMENT', 'place 必须是对象')
  }
  const p = raw as Record<string, unknown>
  for (const banned of ['lat', 'lng', 'latitude', 'longitude']) {
    if (banned in p) throw badRequest('PLACE_COORDINATES_FORBIDDEN', 'place 禁止包含经纬度')
  }
  const read = (key: string): string => {
    const v = p[key]
    if (v === undefined || v === null) return ''
    if (typeof v !== 'string') throw badRequest('INVALID_ARGUMENT', `place.${key} 必须是字符串`)
    const s = v.trim()
    if (s.length > PLACE_FIELD_MAX) {
      throw badRequest('INVALID_ARGUMENT', `place.${key} 不能超过 ${PLACE_FIELD_MAX} 字`)
    }
    return s
  }
  const name = read('name')
  const city = read('city')
  const district = read('district')
  const rawSource = p.source
  if (rawSource !== undefined && rawSource !== 'exif' && rawSource !== 'manual') {
    throw badRequest('INVALID_ARGUMENT', 'place.source 只允许 exif | manual')
  }
  if (!name && !city && !district) return null
  return {
    name: name || (city + district),
    city,
    district,
    source: rawSource === 'manual' ? 'manual' : 'exif'
  }
}

/**
 * V1.8 P1-3 拍摄偏移校验：可选字段。
 *
 * 缺失（undefined/null）返回 undefined —— 落库写 NULL，与"不写这一列"在 data 上
 * 完全等价（老请求体逐字节等价，按 UTC 判日）；存在则必须是 -840..840 的整数，
 * 否则 400 INVALID_ARGUMENT。与迁移 `assets_capture_offset_range` 同一区间。
 */
export function checkOffsetMin(raw: unknown): number | undefined {
  if (raw === undefined || raw === null) return undefined
  if (typeof raw !== 'number' || !Number.isInteger(raw) || raw < -840 || raw > 840) {
    throw badRequest('INVALID_ARGUMENT', 'captured_at_offset_min 必须是 -840..840 的整数')
  }
  return raw
}

@Injectable()
export class UploadService {
  constructor(private readonly db: Db, private readonly storage: StorageService) {}

  /**
   * 申请三层预签名 PUT。
   *
   * @param actorUserId 发起上传的成员（来自会话令牌的 `sub`，**不从 body 取**）。
   *   写入 `assets.uploaded_by_user_id`，用途**只有溯源**（列表里显示「谁传的」），
   *   **永不参与授权**（规则 R3：不实现"我传的只有我能删"，否则造出第二种权限模型）。
   */
  async createTickets(
    householdId: string,
    input: TicketInput,
    actorUserId: string | null = null
  ) {
    if (!/^[0-9a-f]{64}$/i.test(input.content_sha256)) {
      throw badRequest('INVALID_ARGUMENT', 'content_sha256 必须是 64 位十六进制')
    }
    // A02 元数据与 confirm 共用 asset.service 的校验口径（纯函数，不产生模块循环依赖）
    const mediaType = checkMediaType(input.media_type)
    const phash = checkPhash(input.perceptual_hash)
    const place = checkPlace(input.place)
    const offsetMin = checkOffsetMin(input.captured_at_offset_min)
    const got = new Set(input.layers.map((l) => l.layer))
    for (const layer of LAYERS) {
      if (!got.has(layer)) throw badRequest('INVALID_ARGUMENT', `缺少 ${layer} 层`)
    }
    for (const l of input.layers) {
      if (!isLayer(l.layer)) throw badRequest('INVALID_ARGUMENT', `未知层 ${(l as any).layer}`)
      const spec = LAYER_SPEC[l.layer]
      if (spec.width && (l.width !== spec.width || l.height !== spec.height)) {
        throw badRequest('INVALID_ARGUMENT', `${l.layer} 必须是 ${spec.width}×${spec.height}`)
      }
    }

    const sha = input.content_sha256.toLowerCase()

    /*
     * 写入闸（唯一执行点，架构 §3.4）：place 的落库只发生在 createTickets 的两条分支，
     * 服务端在这里按 resolver 的 enabled + epoch 裁决，客户端"带不带 place"只是建议。
     * 老客户端不传 client_epoch → 只看 enabled；关→开期间迟到的旧水位 → 丢弃。
     *
     * **被拒必须是 200 + place_ignored:true，绝不能 400**（规则 R-5）：
     * 用户关了地点索引，老版本小程序照样会带 place 上传，返回 4xx 等于把隐私开关
     * 变成上传故障。
     */
    const policy = await resolveIndexPolicy(this.db.query.bind(this.db) as QueryFn, householdId)
    const clientEpoch = input.client_epoch ?? null
    const placeOk = placeWritable(policy, clientEpoch)
    const placeIgnored = !!place && !placeOk
    const effectivePlace = placeOk ? place : null

    const verified = await this.db.one<{ id: string }>(
      `SELECT id FROM assets
        WHERE household_id = $1 AND content_sha256 = $2 AND upload_status = 'verified' AND deleted_at IS NULL`,
      [householdId, sha]
    )
    if (verified) {
      // 同 sha 重传时若这次带了地名，只补空值，不覆盖用户已看到的地名
      if (effectivePlace) {
        await this.db.query(
          `UPDATE assets
              SET place_name = CASE WHEN place_name = '' THEN $3 ELSE place_name END,
                  place_city = CASE WHEN place_city = '' THEN $4 ELSE place_city END,
                  place_district = CASE WHEN place_district = '' THEN $5 ELSE place_district END,
                  place_source = CASE WHEN place_source = '' THEN $6 ELSE place_source END,
                  place_epoch = CASE WHEN place_name = '' THEN $7::bigint ELSE place_epoch END
            WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL`,
          [
            verified.id,
            householdId,
            effectivePlace.name,
            effectivePlace.city,
            effectivePlace.district,
            effectivePlace.source,
            policy.epoch
          ]
        )
      }
      return {
        upload_id: null,
        asset_id: verified.id,
        deduped: true,
        puts: [],
        place_ignored: placeIgnored
      }
    }

    // 去重之后再判配额：同一张照片重传不该被配额挡下（它不占新空间）
    await this.assertQuota(householdId)

    const pending = await this.db.one<{ id: string }>(
      `SELECT id FROM assets
        WHERE household_id = $1 AND content_sha256 = $2 AND upload_status = 'pending' AND deleted_at IS NULL`,
      [householdId, sha]
    )

    const assetId = pending?.id ?? randomUUID()
    if (!pending) {
      /*
       * 新列在发票阶段就写进 assets（与 captured_at 同一载体）——
       * uploads 表保持零结构变更，续传也不需要新字段来搬运这两项元数据。
       * confirm 再用 COALESCE 回写可选覆盖值；不传时这里的值原样保留。
       *
       * `captured_at_offset_min` 与 `captured_at` 同一载体：缺失写 NULL（列默认即 NULL），
       * 与"不写这一列"在 data 上完全等价。album 的 today_memory / years_ago 依赖它判本地日。
       */
      await this.db.query(
        `INSERT INTO assets
           (id, household_id, content_sha256, bytes, captured_at, captured_at_offset_min,
            media_type, perceptual_hash,
            place_name, place_city, place_district, place_source, place_epoch,
            uploaded_by_user_id)
         VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14)`,
        [
          assetId,
          householdId,
          sha,
          input.bytes,
          input.captured_at,
          offsetMin ?? null,
          mediaType,
          phash,
          effectivePlace?.name || '',
          effectivePlace?.city || '',
          effectivePlace?.district || '',
          effectivePlace?.source || '',
          // 默认 0 = 与存量 epoch 0 对齐；被丢弃的 place 不带上"当前水位"冒充有效数据
          placeOk && place ? policy.epoch : 0,
          /*
           * 上传者溯源。历史行恒 NULL（`uploads` 表没有 user_id 列，回填等于**造事实**：
           * 户内曾 2 人、一人退出后剩 1 人时，按"只剩一人"推定会把退出者的照片记到
           * 留下者名下）。接口对 NULL 返回 `uploaded_by: null`，客户端显示"家庭共享"。
           */
          actorUserId ?? null
        ]
      )
    } else if (mediaType || phash || place || offsetMin !== undefined || actorUserId) {
      // 换票续传：只刷新新传入的元数据，不碰 upload_status / layers 等既有状态。
      // captured_at_offset_min 用 COALESCE 只填空、**不覆盖已落库的非 NULL 值** ——
      // 弱网重放旧票不该把已确认的拍摄时区改回另一个值。
      // uploaded_by_user_id：`COALESCE(已落库, $10)` —— 第一次发票时写下的那个人
      // 才是"谁传的"，续传的人可能只是弱网重试的另一台手机，覆盖等于篡改溯源。
      await this.db.query(
        `UPDATE assets SET media_type = COALESCE($3, media_type),
                           perceptual_hash = COALESCE($4, perceptual_hash),
                           captured_at_offset_min = COALESCE(captured_at_offset_min, $9::smallint),
                           place_name = CASE WHEN place_name = '' THEN $5 ELSE place_name END,
                           place_city = CASE WHEN place_city = '' THEN $6 ELSE place_city END,
                           place_district = CASE WHEN place_district = '' THEN $7 ELSE place_district END,
                           place_source = CASE WHEN place_source = '' THEN $8 ELSE place_source END,
                           place_epoch = CASE WHEN $11::boolean THEN $12::bigint ELSE place_epoch END,
                           uploaded_by_user_id = COALESCE(uploaded_by_user_id, $10::uuid)
          WHERE id = $1 AND household_id = $2`,
        [
          assetId,
          householdId,
          mediaType,
          phash,
          effectivePlace?.name || '',
          effectivePlace?.city || '',
          effectivePlace?.district || '',
          effectivePlace?.source || '',
          offsetMin ?? null,
          actorUserId ?? null,
          !!(placeOk && place),
          policy.epoch
        ]
      )
    }

    const uploadId = randomUUID()
    await this.db.query(
      `INSERT INTO uploads (id, household_id, asset_id, content_sha256, layers, expires_at)
       VALUES ($1, $2, $3, $4, $5, now() + ($6 || ' seconds')::interval)`,
      [uploadId, householdId, assetId, sha, JSON.stringify(input.layers), String(PUT_TTL_S)]
    )

    const puts = input.layers.map((l) => {
      const key = this.storage.keyOf(householdId, assetId, l.layer)
      const contentType = 'image/jpeg'
      return {
        layer: l.layer,
        // 设备与旧客户端仍用绝对 URL；小程序 prod 优先用相对路径走 callContainer。
        // 两者由 storage 内部同一次 exp/sig 计算得出，host 不参与签名。
        url: this.storage.presignPut(key, contentType, PUT_TTL_S),
        container_path: this.storage.presignPutPath(key, contentType, PUT_TTL_S),
        expires_in: PUT_TTL_S,
        headers: { 'Content-Type': contentType }
      }
    })

    return { upload_id: uploadId, asset_id: assetId, deduped: false, puts, place_ignored: placeIgnored }
  }

  /**
   * 上传前的配额闸门。**在发票之前**判，而不是 confirm 之后 ——
   * 票一旦发出去，小程序会真把三层字节推到对象存储，那时再拒绝等于先把盘占了再报错。
   *
   * 已用量按 `assets.bytes` 现算，不维护计数器：多一个计数器就多一处可能与真值背离的地方，
   * 而写入路径只有「confirm 时改 bytes」这一处、行数也就每户几千，SUM 走
   * `assets_household_created_idx` 是可接受的。真到十万张再改成增量维护。
   *
   * `pending` 的资产也算已用（它的 bytes 是客户端申报值）：不这么算，同时传 10 张
   * 就能在 confirm 之前全部绕过配额。
   */
  private async assertQuota(householdId: string): Promise<void> {
    const envQuota = Number(process.env.STORAGE_QUOTA_BYTES || 0)
    const row = await this.db.one<{ used: string | null; quota: string | null }>(
      `SELECT (SELECT COALESCE(SUM(bytes), 0) FROM assets
                WHERE household_id = $1 AND deleted_at IS NULL) AS used,
              (SELECT storage_quota_bytes FROM households WHERE id = $1) AS quota`,
      [householdId]
    )
    const quota = envQuota > 0 ? envQuota : Number(row?.quota || 0)
    if (!(quota > 0)) return // 0 = 不限（仅自建/内测）

    const used = Number(row?.used || 0)
    if (used >= quota) {
      const mb = (n: number) => (n / 1024 / 1024).toFixed(1)
      throw forbidden(
        'STORAGE_QUOTA_EXCEEDED',
        `家庭相册已用 ${mb(used)}MB，达到上限 ${mb(quota)}MB，请先删除一些照片`
      )
    }
  }
}
