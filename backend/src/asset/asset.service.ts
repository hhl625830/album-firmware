/**
 * asset.service.ts — 资产列表、confirm、取图凭证、删除
 *
 * confirm 的口径：**以对象实况为准**。客户端回填的 etag 只是线索，
 * 服务端按对象存储里的实际 ETag 校验，对不上就是没传对（多半被 JSON 序列化了）。
 * 这同时接受「部分层由更早一次请求上传」——续传才不会被误判。
 */
import { Injectable, Logger } from '@nestjs/common'
import { CommandService } from '../command/command.service'
import { Db } from '../common/db'
import { badRequest, notFound } from '../common/http'
import { LAYERS, Layer, StorageService, isLayer } from '../common/storage'

const GET_TTL_S = Number(process.env.GET_TTL_S || 900)

export interface ConfirmInput {
  upload_id: string
  etags: Record<string, string>
}

function normalizeEtag(v: string): string {
  return String(v || '').replace(/^W\//, '').replace(/"/g, '').toLowerCase()
}

@Injectable()
export class AssetService {
  private readonly logger = new Logger('asset')

  constructor(
    private readonly db: Db,
    private readonly storage: StorageService,
    private readonly commands: CommandService
  ) {}

  async list(householdId: string, limit: number, cursor: string | null) {
    const params: any[] = [householdId]
    let where = 'household_id = $1 AND deleted_at IS NULL'
    if (cursor) {
      const decoded = this.decodeCursor(cursor)
      params.push(decoded.createdAt, decoded.id)
      where += ` AND (created_at, id) < ($2::timestamptz, $3::uuid)`
    }
    params.push(limit + 1)

    const rows = await this.db.query<any>(
      `SELECT id, layers, upload_status, index_status, created_at
         FROM assets WHERE ${where}
        ORDER BY created_at DESC, id DESC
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
        created_at: new Date(r.created_at).toISOString()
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
      const head = this.storage.head(key)
      if (!head.exists) throw badRequest('LAYER_MISSING', `${layer} 层对象不存在，请重新上传`)

      const claimed = input.etags[layer]
      if (!claimed) throw badRequest('ETAG_REQUIRED', `缺少 ${layer} 的 ETag`)
      if (normalizeEtag(claimed) !== normalizeEtag(head.etag!)) {
        throw badRequest('ETAG_MISMATCH', `${layer} 层 ETag 与对象不符（二进制可能被改写）`)
      }

      stored[layer] = { key, etag: head.etag, bytes: head.bytes, width: decl.width, height: decl.height }
      totalBytes += head.bytes
    }

    const verified = await this.db.tx(async (q) => {
      await q('UPDATE uploads SET confirmed_at = now() WHERE id = $1', [upload.id])
      const rows = await q<any>(
        `UPDATE assets
            SET layers = $2, bytes = $3, upload_status = 'verified', index_status = $4
          WHERE id = $1 AND household_id = $5 AND deleted_at IS NULL
          RETURNING id, upload_status, index_status`,
        [
          assetId,
          JSON.stringify(stored),
          totalBytes,
          // 没有 ai-service 时先给 ready，否则列表永远停在「索引中」，界面无法自证链路通
          String(process.env.INDEX_MODE || 'mock') === 'mock' ? 'ready' : 'queued',
          householdId
        ]
      )
      if (!rows.length) throw notFound('ASSET_NOT_FOUND', '资产不存在')
      return rows[0]
    })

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
    const { removed, failed } = this.storage.removeAsset(householdId, assetId, row.layers)
    for (const key of failed) {
      this.logger.warn(`对象删除失败，留待 GC：${key}`)
    }
    return { asset_id: assetId, deleted: true, purged: removed }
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
