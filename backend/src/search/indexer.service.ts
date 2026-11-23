/**
 * indexer.service.ts — 真模式索引状态机（queued → processing → ready / failed）
 *
 * 每轮扫 index_status IN ('queued','failed') 的本户资产：
 *   processing → 取 search_text（无 asset_index 行则用 demoTextFor 兜底并建行）
 *              → EmbeddingClient 取向量 → upsert asset_index → ready；
 *   单条异常 → failed 且打全 asset_id，不阻塞同批其它资产。
 *
 * mock 模式下本服务完全空转（不改任何行）：confirm 已直接置 ready，
 * 因此既有 e2e 的「confirm → ready」语义一个字节都不变。
 */
import { Injectable, Logger } from '@nestjs/common'
import { Db } from '../common/db'
import { EmbeddingClient } from './embedding-client'
import { resolveSearchConfig } from './search.types'
import { demoTextFor } from './vocab'

/** 单轮最多处理多少条，避免大批量把内存和上游打满 */
const BATCH_SIZE = 20
const INDEX_VERSION = 'v1'

export interface IndexRow {
  asset_id: string
  household_id: string
  content_sha256: string
  search_text: string | null
  source: string | null
}

@Injectable()
export class IndexerService {
  private readonly logger = new Logger('indexer')
  private readonly config = resolveSearchConfig()
  private running = false

  constructor(private readonly db: Db, private readonly embedder: EmbeddingClient) {}

  /** 扫一轮，返回本轮处理条数（含成功与失败）。并发调用直接返回 0。 */
  async scanOnce(): Promise<number> {
    if (this.config.index_mode !== 'real' || this.running) return 0
    this.running = true
    try {
      const rows = await this.db.query<IndexRow>(
        `SELECT a.id AS asset_id, a.household_id, a.content_sha256,
                ai.search_text, ai.source
           FROM assets a
           LEFT JOIN asset_index ai
             ON ai.asset_id = a.id AND ai.household_id = a.household_id
          WHERE a.index_status IN ('queued', 'failed')
            AND a.deleted_at IS NULL AND a.upload_status = 'verified'
          ORDER BY a.created_at DESC, a.id DESC
          LIMIT $1`,
        [BATCH_SIZE]
      )
      let processed = 0
      for (const row of rows) {
        await this.processRow(row)
        processed++
      }
      return processed
    } finally {
      this.running = false
    }
  }

  private async processRow(row: IndexRow): Promise<void> {
    const assetId = String(row.asset_id)
    const householdId = String(row.household_id)
    try {
      await this.db.query(
        `UPDATE assets SET index_status = 'processing'
          WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL`,
        [assetId, householdId]
      )

      const seeded = String(row.search_text || '').trim()
      const text = seeded || demoTextFor(row.content_sha256)
      const source = seeded ? String(row.source || 'seed') : 'demo-vocab'
      const embedded = await this.embedder.embedQuery(text, householdId, `index:${assetId}`)
      // 显式拼数组字面量再 ::double precision[]：pg 与 pglite 的数组绑定行为不同，
      // 拼字面量可避开驱动差异（向量数字全来自 ai-service，非用户可控字符串）。
      const literal = `{${embedded.vector.map((v) => (Number.isFinite(v) ? v : 0)).join(',')}}`
      await this.db.query(
        `INSERT INTO asset_index
           (asset_id, household_id, search_text, embedding, source, index_version, model, updated_at)
         VALUES ($1, $2, $3, $4::double precision[], $5, $6, $7, now())
         ON CONFLICT (asset_id) DO UPDATE SET
           search_text   = EXCLUDED.search_text,
           embedding     = EXCLUDED.embedding,
           source        = EXCLUDED.source,
           index_version = EXCLUDED.index_version,
           model         = EXCLUDED.model,
           updated_at    = now()`,
        [assetId, householdId, text, literal, source, INDEX_VERSION, embedded.provider]
      )
      await this.db.query(
        `UPDATE assets SET index_status = 'ready'
          WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL`,
        [assetId, householdId]
      )
    } catch (err) {
      // 单条失败不阻塞其它：失败行留 failed，等下一轮或手工 /reindex 重试
      this.logger.error(
        `index_fail asset_id=${assetId} household=${householdId} err=${(err as Error)?.message ?? String(err)}`
      )
      await this.db
        .query(
          `UPDATE assets SET index_status = 'failed'
            WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL`,
          [assetId, householdId]
        )
        .catch(() => {})
    }
  }
}
