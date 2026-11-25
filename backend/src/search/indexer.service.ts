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
import { isProduction } from '../common/config'
import { Db } from '../common/db'
import { EmbeddingClient } from './embedding-client'
import { resolveSearchConfig } from './search.types'
import { demoTextFor } from './vocab'

/** 单轮最多处理多少条，避免大批量把内存和上游打满 */
const BATCH_SIZE = 20
const INDEX_VERSION = 'v1'
/** 每 N 轮做一次切档对账（默认 5s 一轮 → 约 5 分钟一次），成本是一次带子查询的 UPDATE */
const RECONCILE_EVERY_SCANS = 60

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
  /** 与 SearchService 同一条纪律：生产不编造标签（见 search.service.ts 的 allowDemoVocab） */
  private readonly allowDemoVocab = !isProduction()
  private running = false
  private scans = 0

  constructor(private readonly db: Db, private readonly embedder: EmbeddingClient) {}

  /**
   * 切档对账：`INDEX_MODE=mock → real` 时必须先跑这一句，否则存量照片会「人间蒸发」。
   *
   * mock 档的 confirm 直接把 `index_status` 置 `ready`（那时只有词面检索，不需要向量），
   * 而 indexer 只扫 `queued`/`failed` —— 切到 real 之后，这批 ready 资产既不会被扫到，
   * 也没有 embedding 可算，向量检索与词面兜底都看不到它们。表现形式是「照片还在相册里，
   * 但搜什么都说没找到」，且**没有任何报错**，只能靠人肉发现。
   *
   * 判据三条同时成立才重排：已有真实标签文本、没有可用向量、向量维度或版本不符。
   * 没有标签的资产不重排（没有可嵌入的内容），否则会变成每轮重试失败的死循环。
   */
  async reconcile(): Promise<number> {
    if (this.config.index_mode !== 'real') return 0
    try {
      const rows = await this.db.query<{ id: string }>(
        `UPDATE assets a
            SET index_status = 'queued'
          WHERE a.deleted_at IS NULL
            AND a.upload_status = 'verified'
            AND a.index_status = 'ready'
            AND EXISTS (
                  SELECT 1 FROM asset_index ai
                   WHERE ai.asset_id = a.id AND ai.household_id = a.household_id
                     AND coalesce(ai.search_text, '') <> ''
                )
            AND NOT EXISTS (
                  SELECT 1 FROM asset_index ai
                   WHERE ai.asset_id = a.id AND ai.household_id = a.household_id
                     AND ai.embedding IS NOT NULL
                     AND ai.index_version = $1
                     AND array_length(ai.embedding, 1) = $2
                )
          RETURNING a.id`,
        [INDEX_VERSION, this.config.embed_dim]
      )
      if (rows.length > 0) {
        this.logger.warn(`index_reconcile requeued=${rows.length} reason=vector_missing_or_stale`)
      }
      return rows.length
    } catch (err) {
      // 对账失败不该拖垮扫描主流程：记一条就够，下一轮再来
      this.logger.error(`index_reconcile_failed err=${(err as Error)?.message ?? String(err)}`)
      return 0
    }
  }

  /** 扫一轮，返回本轮处理条数（含成功与失败）。并发调用直接返回 0。 */
  async scanOnce(): Promise<number> {
    if (this.config.index_mode !== 'real' || this.running) return 0
    this.running = true
    try {
      if (this.scans % RECONCILE_EVERY_SCANS === 0) await this.reconcile()
      this.scans++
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
      if (!seeded && !this.allowDemoVocab) {
        /*
         * 生产环境没有标签就没有可嵌入的内容。这里必须收敛到终态，否则每轮扫描都会
         * 重试同一行、并把 ai-service 的空文本 400 一路刷成失败率。
         * 收敛成 ready 的语义是「索引侧已无待办」，不是「可搜」—— 检索侧靠空文本
         * 自然剔除它（rank 的 score=0）。用户补标签后由 label 链路重新入队。
         */
        await this.db.query(
          `UPDATE assets SET index_status = 'ready'
            WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL`,
          [assetId, householdId]
        )
        return
      }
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
