/**
 * asset.service.ts — 资产列表、confirm、取图凭证、删除
 *
 * confirm 的口径：**以对象实况为准**。客户端回填的 etag 只是线索，
 * 服务端按对象存储里的实际 ETag 校验，对不上就是没传对（多半被 JSON 序列化了）。
 * 这同时接受「部分层由更早一次请求上传」——续传才不会被误判。
 *
 * 语义标签（caption/tags）是 confirm 的**可选附加物**：只写 asset_index.search_text
 * 并标 source='pipeline'，不改存储层、不改 index_status、不改返回体。
 * 不带标签时行为与加标签之前完全一致（检索仍走 seed / demo-vocab 兜底）。
 */
import { Injectable, Logger } from '@nestjs/common'
import { CommandService } from '../command/command.service'
import { providerModes } from '../common/config'
import { Db } from '../common/db'
import type { QueryFn } from '../common/db'
import { badRequest, notFound } from '../common/http'
import { LAYERS, Layer, StorageService, isLayer } from '../common/storage'
import { LabelJobService } from '../label/label-job.service'
import { resolveIndexPolicy } from '../privacy/place-index.policy'
import { buildSearchText } from '../search/label-text'

const GET_TTL_S = Number(process.env.GET_TTL_S || 900)

export interface ConfirmInput {
  upload_id: string
  etags: Record<string, string>
  /**
   * 可选语义标签（caption / tags）。都不给 → 与历史行为**逐字节一致**：
   * 不写 asset_index，检索走 seed / demo-vocab 兜底。
   * 校验与装配统一在 search/label-text.ts，这里只做透传，不重复判长度。
   */
  caption?: string | null
  tags?: unknown
  /** A02 可选格式标注；不传时保留票据阶段写入的值，绝不用默认值覆盖 */
  media_type?: string | null
  /** A02 可选 64bit dHash（16 位 hex）；不传时保留原值 */
  perceptual_hash?: string | null
}

function normalizeEtag(v: string): string {
  return String(v || '').replace(/^W\//, '').replace(/"/g, '').toLowerCase()
}

const MEDIA_TYPE_RE = /^image\/(jpeg|png|heic)$/
const PHASH_RE = /^[0-9a-f]{16}$/i

/** A02 元数据校验：upload.service 与 confirm 共用这一处口径，避免两处正则漂移 */
export function checkMediaType(value: string | null | undefined): string | null {
  if (value === null || value === undefined) return null
  if (!MEDIA_TYPE_RE.test(value)) throw badRequest('INVALID_ARGUMENT', 'media_type 必须是 image/jpeg、image/png 或 image/heic')
  return value
}

export function checkPhash(value: string | null | undefined): string | null {
  if (value === null || value === undefined) return null
  if (!PHASH_RE.test(value)) throw badRequest('INVALID_ARGUMENT', 'perceptual_hash 必须是 16 位 hex（64bit dHash）')
  return value.toLowerCase()
}

@Injectable()
export class AssetService {
  private readonly logger = new Logger('asset')

  constructor(
    private readonly db: Db,
    private readonly storage: StorageService,
    private readonly commands: CommandService,
    private readonly jobs: LabelJobService
  ) {}

  /**
   * 资产列表（游标，不用 offset）。
   *
   * `uploaded_by`（T25）：**只溯源、不授权**（规则 R3）。取数方式刻意是
   * `LEFT JOIN members ON (user_id, household_id)` **且不带 `left_at IS NULL`** ——
   * 成员退出/被移除后，「这张是谁传的」仍然要能读（§1.1 软删不删行就是为这个）。
   * `members UNIQUE (household_id, user_id)` 保证这个 join 每个 asset 至多命中一行，
   * 不会复制行、也不会改变游标语义。
   *
   * 历史行 `uploaded_by_user_id` 恒 NULL（不回填，见 §1.6）→ 返回 `null`，
   * 客户端显示"家庭共享"。迟到的真相不如明确的未知。
   */
  async list(householdId: string, limit: number, cursor: string | null) {
    /*
     * 读取闸是**兜底**，不替代写入闸：库里若有历史粗地名（关闭前落库的），
     * 关闭后也必须返回 ''。只靠写入闸时库里仍躺着数据，开关一开就复活。
     */
    const policy = await resolveIndexPolicy(this.db.query.bind(this.db) as QueryFn, householdId)
    const params: any[] = [householdId]
    let where = 'a.household_id = $1 AND a.deleted_at IS NULL'
    if (cursor) {
      const decoded = this.decodeCursor(cursor)
      params.push(decoded.createdAt, decoded.id)
      where += ` AND (a.created_at, a.id) < ($2::timestamptz, $3::uuid)`
    }
    params.push(limit + 1)

    const rows = await this.db.query<any>(
      `SELECT a.id, a.layers, a.upload_status, a.index_status, a.created_at, a.captured_at, a.favorite,
              a.media_type, a.place_name, a.place_city, a.place_district,
              u.user_id AS uploader_id, u.display_name AS uploader_name
         FROM assets a
         LEFT JOIN members u
                ON u.user_id = a.uploaded_by_user_id
               AND u.household_id = a.household_id
        WHERE ${where}
        ORDER BY a.created_at DESC, a.id DESC
        LIMIT $${params.length}`,
      params
    )

    const page = rows.slice(0, limit)
    const last = page[page.length - 1]
    return {
      items: page.map((r) => ({
        asset_id: r.id,
        thumb_url: this.thumbOf(r.layers),
        /**
         * L1（800×480）预览地址。列表只用 L2 缩略图，点开看大图必须给 L1 ——
         * 320×192 放大到整屏会糊，而且 L1 正是相框实际显示的那一档，
         * 「预览所见 = 上屏所得」，比给原图（动辄十几 MB）也更省流。
         */
        preview_url: this.previewOf(r.layers),
        upload_status: r.upload_status,
        index_status: r.index_status,
        created_at: new Date(r.created_at).toISOString(),
        /** 拍摄时间缺失就是 null：绝不用 created_at（上传时间）兜底 */
        capture_time: r.captured_at ? new Date(r.captured_at).toISOString() : null,
        /** 上传时间：created_at 的对外别名，不新增 DB 列 */
        upload_time: new Date(r.created_at).toISOString(),
        favorite: r.favorite === true,
        media_type: r.media_type ?? null,
        /**
         * V1.6/V1.7：只给粗地名文本，不返回坐标；关闭地点索引时脱敏为 ''。
         * 注意 `media_type` / `caption` / `search_text` 里的画面地标词**不在这里清**——
         * 那是 VLM 从像素识别出的描述，不是 EXIF 逆地理产物（架构 §3.7）。
         */
        place_name: policy.enabled ? r.place_name || '' : '',
        place_city: policy.enabled ? r.place_city || '' : '',
        place_district: policy.enabled ? r.place_district || '' : '',
        /** V1.7：谁传的（仅溯源）；历史行为 null */
        uploaded_by: r.uploader_id
          ? { user_id: r.uploader_id as string, display_name: (r.uploader_name as string) || '' }
          : null
      })),
      next_cursor: rows.length > limit ? this.encodeCursor(last.created_at, last.id) : null
    }
  }

  async confirm(householdId: string, assetId: string, input: ConfirmInput) {
    const upload = await this.db.one<any>(
      `SELECT id, asset_id, layers, confirmed_at FROM uploads
        WHERE id = $1 AND household_id = $2 AND asset_id = $3`,
      [input.upload_id, householdId, assetId]
    )
    if (!upload) throw notFound('UPLOAD_NOT_FOUND', '上传记录不存在')

    const declared = (upload.layers || []) as { layer: Layer; width: number; height: number }[]
    const stored: Record<string, any> = {}
    let totalBytes = 0

    for (const layer of LAYERS) {
      const decl = declared.find((d) => d.layer === layer)
      if (!decl) throw badRequest('INVALID_ARGUMENT', `上传记录缺少 ${layer} 层`)

      const key = this.storage.keyOf(householdId, assetId, layer)
      const head = await this.storage.head(key)
      if (!head.exists) throw badRequest('LAYER_MISSING', `${layer} 层对象不存在，请重新上传`)

      const claimed = input.etags[layer]
      if (!claimed) throw badRequest('ETAG_REQUIRED', `缺少 ${layer} 的 ETag`)
      if (normalizeEtag(claimed) !== normalizeEtag(head.etag!)) {
        throw badRequest('ETAG_MISMATCH', `${layer} 层 ETag 与对象不符（二进制可能被改写）`)
      }

      stored[layer] = { key, etag: head.etag, bytes: head.bytes, width: decl.width, height: decl.height }
      totalBytes += head.bytes
    }

    /*
     * 标签与 confirm 在**同一个事务**里落库，顺序是：uploads → assets → asset_index。
     * 放在 assets 之后是有原因的：UPDATE assets 的 WHERE 带 household_id，
     * 它先成功才证明「这张资产确实属于本户且未删除」，再拿 householdId 去写 asset_index
     * 才是安全的 —— FK 只保证 asset 存在，不保证同户（跨户写索引入口就是这么来的）。
     *
     * 只写 search_text / source / index_version，**不动** embedding 与 index_status：
     *   - embedding 归 indexer 管（real 模式会按新 search_text 重算），
     *     reindex 清向量也只在 /reindex 里做，confirm 顺手清等于把别人的状态机搅乱；
     *   - index_status 由上面那句 UPDATE 决定（mock=ready / real=queued），一字不改。
     *
     * buildSearchText 抛 400 时整个事务回滚（上传记录也不会被确认）：
     * 客户端去掉非法 tags 重试即可，不会留下「一半确认一半没标签」的中间态。
     *
     * 已知边界：deduped 分支（upload.service 命中同 sha 已 verified）根本不发 upload_id、
     * 也不走 confirm，所以**补传标签不会作用于已存在的资产**——存量补标签走
     * scripts/label_assets.mjs，那里复用同一个 buildSearchText。
     */
    let labelChars = 0
    let labelTagCount = 0

    const verified = await this.db.tx(async (q) => {
      await q('UPDATE uploads SET confirmed_at = now() WHERE id = $1', [upload.id])
      /*
       * 对账闸（架构 §3.4）：ticket 发票之后用户可能关了地点索引。
       * `place_epoch < 当前 epoch` 的资产在这里被清空 —— 在途 ticket 不会把旧地名复活。
       * `NOT NULL DEFAULT 0` 保证比较不会因 NULL 而失效。
       */
      const policy = await resolveIndexPolicy(q, householdId)
      const rows = await q<any>(
        `UPDATE assets
            SET layers = $2, bytes = $3, upload_status = 'verified', index_status = $4,
                media_type = COALESCE($6::text, media_type),
                perceptual_hash = COALESCE($7::text, perceptual_hash),
                place_name     = CASE WHEN $8::bigint > place_epoch THEN '' ELSE place_name END,
                place_city     = CASE WHEN $8::bigint > place_epoch THEN '' ELSE place_city END,
                place_district = CASE WHEN $8::bigint > place_epoch THEN '' ELSE place_district END,
                place_source   = CASE WHEN $8::bigint > place_epoch THEN '' ELSE place_source END,
                place_epoch    = GREATEST(place_epoch, $8::bigint)
          WHERE id = $1 AND household_id = $5 AND deleted_at IS NULL
          RETURNING id, upload_status, index_status`,
        [
          assetId,
          JSON.stringify(stored),
          totalBytes,
          // mock 档只有词面检索（不需要向量）→ 直接 ready；real 档交给 indexer 排队
          providerModes().index === 'mock' ? 'ready' : 'queued',
          householdId,
          checkMediaType(input.media_type),
          checkPhash(input.perceptual_hash),
          policy.epoch
        ]
      )
      if (!rows.length) throw notFound('ASSET_NOT_FOUND', '资产不存在')

      const label = buildSearchText(input.caption, input.tags)
      if (label) {
        /*
         * 用户手填 = label_source='user'（锁定态）。source 仍是 'pipeline'：
         * 它只标写入通道，不标作者，也不加 vlm 枚举（设计 §0.1）。
         * WHERE asset_index.household_id=$2 是第二道跨户锁。
         */
        await q(
          `INSERT INTO asset_index
             (asset_id, household_id, search_text, source, label_source, index_version, updated_at)
           VALUES ($1, $2, $3, 'pipeline', 'user', 'v1', now())
           ON CONFLICT (asset_id) DO UPDATE SET
             household_id  = EXCLUDED.household_id,
             search_text   = EXCLUDED.search_text,
             source        = 'pipeline',
             label_source  = 'user',
             index_version = 'v1',
             updated_at    = now()
           WHERE asset_index.household_id = $2`,
          [assetId, householdId, label.text]
        )
        labelChars = label.text.length
        labelTagCount = label.tags.length
      }

      /*
       * 入队排在标签 upsert 之后、且共用同一个事务：worker 看不见未提交的任务，
       * 回写 SQL 再带 label_source CASE 守卫做第二道锁 —— 两道保证下用户永远赢。
       * 未填描述也要入队：VLM 正是给「没写字的照片」补标签的。
       */
      await this.jobs.enqueueInTx(q, assetId, householdId)
      return rows[0]
    })

    // 只记长度与条数，不记标签内容：caption 可能是家庭照片里的私事
    if (labelChars > 0) {
      this.logger.log(`label_upsert asset=${assetId} chars=${labelChars} tags=${labelTagCount}`)
    }

    return {
      asset_id: assetId,
      upload_status: verified.upload_status,
      index_status: verified.index_status,
      bytes: totalBytes
    }
  }

  /** 设备换 L1 短时效凭证；服务端只发凭证，不发图片 */
  async downloadUrl(householdId: string, assetId: string, layer: Layer) {
    const asset = await this.db.one<any>(
      `SELECT id, layers FROM assets
        WHERE id = $1 AND household_id = $2 AND upload_status = 'verified' AND deleted_at IS NULL`,
      [assetId, householdId]
    )
    if (!asset) throw notFound('ASSET_NOT_FOUND', '资产不存在或未完成上传')

    const meta = asset.layers?.[layer]
    if (!meta?.key) throw notFound('LAYER_NOT_FOUND', `${layer} 层不存在`)

    return {
      asset_id: assetId,
      layer,
      url: this.storage.presignGet(meta.key, GET_TTL_S),
      expires_in: GET_TTL_S
    }
  }

  /**
   * 删除照片：软删记录 + **物理删除三层对象**。
   *
   * 顺序是「先删资产、再作废队列」，不能反过来：作废成功而删除失败时，
   * 用户以为删掉了、其实没有，而且刚推下去的那条命令还被吞了。
   * 两句没有包在同一个事务里 —— 中途宕机的最坏结果只是回到「命令还在」的旧状态
   * （设备取图 404 → 按致命错误 ack），不会产生错误归属，也比跨模块共享事务简单。
   *
   * 对象删除放在最后且**吞掉异常**：此时用户视角已经删成功，任何 IO 错误都不该
   * 翻成 500（那会让一条已生效的删除显示为失败）。删不掉的就留给 GC 兜底重试，
   * 见 maintenance/storage-gc.service.ts。
   *
   * 为什么用 `layers[layer].key` 之余还要回退到 `keyOf()`：上传到一半（未 confirm）
   * 的资产 `layers` 是 `{}`，但对象可能已经 PUT 上去了。只按记录删会留下永远没人认领的
   * 孤儿文件；key 是确定性拼出来的，推一次就能顺手清干净。
   */
  async remove(householdId: string, assetId: string) {
    const row = await this.db.one<{ id: string; layers: any }>(
      `UPDATE assets SET deleted_at = now()
        WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL
        RETURNING id, layers`,
      [assetId, householdId]
    )
    if (!row) throw notFound('ASSET_NOT_FOUND', '资产不存在')
    await this.commands.voidPendingForAsset(householdId, assetId)
    const { removed, failed } = await this.storage.removeAsset(householdId, assetId, row.layers)
    for (const key of failed) {
      this.logger.warn(`对象删除失败，留待 GC：${key}`)
    }
    return {
      asset_id: assetId,
      deleted: true,
      purged: removed,
      // A06 用户确认删除后的回收回执：只给计数，不暴露对象键 / 存储路径。
      purge_receipt: {
        asset_id: assetId,
        tombstoned: true,
        objects_removed: removed,
        objects_failed: failed.length
      }
    }
  }

  /**
   * 收藏状态（A02）的**唯一写者**。
   *
   * confirm / remove / reindex 都不碰 favorite 列；A03 收藏模板与 A05 排序只读。
   * UPDATE 的 WHERE 带 household_id + deleted_at，跨户或已删资产一律 404，
   * 不泄露「这张资产存在但不属于你」这一信息。
   */
  async favorite(householdId: string, assetId: string, favorite: boolean) {
    const rows = await this.db.query<{ id: string; favorite: boolean }>(
      `UPDATE assets SET favorite = $3
        WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL
        RETURNING id, favorite`,
      [assetId, householdId, favorite]
    )
    if (!rows.length) throw notFound('ASSET_NOT_FOUND', '资产不存在')
    return { asset_id: assetId, favorite: rows[0].favorite === true }
  }

  /**
   * 重排索引：failed/ready 资产重置为 queued 并清掉旧向量，交给 IndexerService 重跑。
   * household_id 只从 guard 注入的参数进来；只动本户、未删除、已 verified 的资产。
   * 清 embedding 是必要的：检索只认 ready + 有向量，留旧向量会在 processing 窗口里
   * 命中上一版模型的排序结果（架构 §5.2「换模型不原地覆盖」的轻量版）。
   */
  async reindex(householdId: string, assetId: string) {
    const row = await this.db.one<any>(
      `UPDATE assets SET index_status = 'queued'
        WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL
          AND upload_status = 'verified' AND index_status IN ('failed', 'ready')
        RETURNING id, index_status`,
      [assetId, householdId]
    )
    if (!row) throw notFound('ASSET_NOT_FOUND', '资产不存在或当前状态不可重排')
    await this.db.query(
      `UPDATE asset_index SET embedding = NULL, updated_at = now()
        WHERE asset_id = $1 AND household_id = $2`,
      [assetId, householdId]
    )
    return { asset_id: assetId, index_status: 'queued' }
  }

  private thumbOf(layers: any): string {
    const key = layers?.L2?.key
    return key ? this.storage.presignGet(key, GET_TTL_S) : ''
  }

  /** L1（800×480）：大图预览与相框上屏是同一档，所见即所得 */
  private previewOf(layers: any): string {
    const key = layers?.L1?.key
    return key ? this.storage.presignGet(key, GET_TTL_S) : ''
  }

  private encodeCursor(createdAt: Date, id: string): string {
    return Buffer.from(`${new Date(createdAt).toISOString()}|${id}`, 'utf8').toString('base64url')
  }

  private decodeCursor(cursor: string): { createdAt: string; id: string } {
    const raw = Buffer.from(cursor, 'base64url').toString('utf8')
    const sep = raw.lastIndexOf('|')
    if (sep <= 0) throw badRequest('INVALID_CURSOR', '游标格式不正确')
    const createdAt = raw.slice(0, sep)
    const id = raw.slice(sep + 1)
    if (!/^\d{4}-\d{2}-\d{2}T/.test(createdAt) || !id) throw badRequest('INVALID_CURSOR', '游标格式不正确')
    return { createdAt, id }
  }
}
