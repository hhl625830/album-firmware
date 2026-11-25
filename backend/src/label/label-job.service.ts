/**
 * label-job.service.ts — 打标任务的入队 / 领取 / 收尾（所有 SQL 带 household_id）
 *
 * 入队用 `enqueueInTx(q, ...)` 接收调用方的事务句柄：confirm 里与标签 upsert
 * 同事务、且排在 upsert 之后 —— worker 看不见未提交的任务，用户永远赢。
 *
 * claim 在 `db.tx()` 内做 SELECT + UPDATE status='processing' RETURNING：
 * pglite 的事务是全局串行锁，**这里绝不做网络调用**（VLM 调用在 worker 的事务外）。
 */
import { Injectable } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { Db, QueryFn } from '../common/db'
import { LabelJob, LabelStatusView } from './label.types'

const ENQUEUE_SQL = `INSERT INTO label_jobs (id, asset_id, household_id, status, next_run_at)
  VALUES ($1, $2, $3, 'queued', now())
  ON CONFLICT (asset_id) DO NOTHING`

const CLAIM_SQL = `SELECT j.id, j.asset_id, j.household_id, j.attempts, j.max_attempts,
       a.layers->'L0'->>'key'   AS l0_key,
       a.layers->'L0'->>'width'  AS l0_w,
       a.layers->'L0'->>'height' AS l0_h,
       ai.label_source
  FROM label_jobs j
  JOIN assets a ON a.id = j.asset_id AND a.household_id = j.household_id AND a.deleted_at IS NULL
  LEFT JOIN asset_index ai ON ai.asset_id = j.asset_id AND ai.household_id = j.household_id
 WHERE j.status IN ('queued', 'failed')
   AND j.next_run_at <= now()
   AND j.attempts < j.max_attempts
 ORDER BY j.next_run_at, j.created_at
 LIMIT $1`

const MARK_PROCESSING_SQL = `UPDATE label_jobs SET status = 'processing', updated_at = now()
  WHERE id = $1 AND household_id = $2 AND status IN ('queued', 'failed')
  RETURNING id`

const FINISH_SQL = `UPDATE label_jobs
     SET status = 'succeeded', skipped_reason = $3, updated_at = now()
   WHERE id = $1 AND household_id = $2`

const FAIL_SQL = `UPDATE label_jobs
     SET status = CASE WHEN attempts + 1 >= max_attempts THEN 'failed' ELSE 'queued' END,
         attempts = attempts + 1,
         next_run_at = $3::timestamptz,
         last_error_code = $4,
         updated_at = now()
   WHERE id = $1 AND household_id = $2`

const RETRY_SQL = `UPDATE label_jobs
     SET status = 'queued', attempts = 0, next_run_at = now(),
         last_error_code = NULL, skipped_reason = NULL, updated_at = now()
   WHERE asset_id = $1 AND household_id = $2 AND status = 'failed'
  RETURNING id, asset_id, household_id, status, attempts, max_attempts,
          last_error_code, skipped_reason, next_run_at, updated_at`

const STATUS_SQL = `SELECT asset_id, status, attempts, max_attempts,
       last_error_code, skipped_reason, next_run_at, updated_at
  FROM label_jobs WHERE asset_id = $1 AND household_id = $2`

@Injectable()
export class LabelJobService {
  constructor(private readonly db: Db) {}

  /** 在调用方事务内入队；ON CONFLICT 让重复 confirm 不产生第二条任务。 */
  async enqueueInTx(q: QueryFn, assetId: string, householdId: string): Promise<void> {
    await q(ENQUEUE_SQL, [randomUUID(), assetId, householdId])
  }

  /** 领取单条到 processing。claim 本身是唯一一处任务表写事务。 */
  async claimOne(limit: number): Promise<LabelJob | null> {
    return this.db.tx(async (q) => {
      const rows = await q<LabelJob>(CLAIM_SQL, [limit])
      if (!rows.length) return null
      const job = rows[0]
      const claimed = await q<{ id: string }>(MARK_PROCESSING_SQL, [job.id, job.household_id])
      if (!claimed.length) return null
      return job
    })
  }

  async finish(id: string, householdId: string, skippedReason: string | null): Promise<void> {
    await this.db.query(FINISH_SQL, [id, householdId, skippedReason])
  }

  /**
   * 失败收尾：attempts+1；未达上限置 queued 并按 5s × 2^attempts 退避，
   * 达上限置 failed 等人工 /retry。nextRunAt 由 JS 算好后以 ::timestamptz 绑定。
   */
  async fail(id: string, householdId: string, code: string, nextRunAt: Date): Promise<void> {
    await this.db.query(FAIL_SQL, [id, householdId, nextRunAt.toISOString(), code])
  }

  /** failed → queued 并清零尝试；非 failed 返回 null（Controller 转 409）。 */
  async retry(assetId: string, householdId: string): Promise<LabelStatusView | null> {
    const rows = await this.db.query<any>(RETRY_SQL, [assetId, householdId])
    return rows.length ? this.toView(rows[0]) : null
  }

  async statusOf(assetId: string, householdId: string): Promise<LabelStatusView | null> {
    const row = await this.db.one<any>(STATUS_SQL, [assetId, householdId])
    return row ? this.toView(row) : null
  }

  private toView(row: any): LabelStatusView {
    const iso = (v: unknown): string => (v ? new Date(v as string).toISOString() : '')
    return {
      asset_id: String(row.asset_id),
      status: row.status,
      attempts: Number(row.attempts),
      max_attempts: Number(row.max_attempts),
      last_error_code: row.last_error_code ?? null,
      skipped_reason: row.skipped_reason ?? null,
      next_run_at: iso(row.next_run_at),
      updated_at: iso(row.updated_at)
    }
  }
}
