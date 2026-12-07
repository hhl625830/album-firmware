/**
 * label.worker.ts — 打标扫描（事务外调 VLM，收尾守卫式回写）
 *
 * 时序纪律（pglite 的 Db.tx() 是全局串行锁）：
 *   claim 在事务内 → **网络调用在事务外** → 回写另起事务 → 任务收尾。
 * 把网络调用放进事务会堵死所有 confirm，这是 P0 最贵的错误。
 *
 * 去标识化：claim SQL 只取 layers.L0.key / width / height，绝无 L1/L2/原图路径；
 * guardL0 复核长边 ≤1024，超限直接 L0_TOO_LARGE，不缩放、不重编码、不出网。
 *
 * 日志（§4.1）只记 caption_len / tags_count / code / asset_id / attempts / provider / ms，
 * 绝不记 caption、tag、图片 hash、household_id 或 exception message。
 */
import { Injectable, Logger } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import { Db } from '../common/db'
import { ApiError } from '../common/http'
import { StorageService } from '../common/storage'
import { buildSearchText, BuiltLabel } from '../search/label-text'
import { CaptionClient } from './caption-client'
import { LabelJobService } from './label-job.service'
import { CaptionResult, LabelConfig, LabelJob, resolveLabelConfig } from './label.types'

const MAX_PER_SCAN = 20
const MAX_L0_EDGE = 1024
const BACKOFF_BASE_MS = 5000

/** 回写 SQL（§3.2）：四个 CASE 判定一致、右侧全读更新前行值、WHERE 带 household_id。
 *  不出现 embedding / index_version / model / index_status。 */
const WRITE_BACK_SQL = `INSERT INTO asset_index
  (asset_id, household_id, search_text, source, label_source, index_version, updated_at)
VALUES ($1, $2, $3, 'pipeline', 'vlm', 'v1', now())
ON CONFLICT (asset_id) DO UPDATE SET
  search_text  = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN EXCLUDED.search_text ELSE asset_index.search_text END,
  source       = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN 'pipeline' ELSE asset_index.source END,
  label_source = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN 'vlm' ELSE asset_index.label_source END,
  updated_at   = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN now() ELSE asset_index.updated_at END
WHERE asset_index.household_id = $2`

/** real 档附加（§3.2，照 label_assets.mjs 既有口径）：仅确实改成 vlm 时才清向量。 */
const CLEAR_EMBEDDING_SQL = `UPDATE asset_index SET embedding = NULL, updated_at = now()
 WHERE asset_id = $1 AND household_id = $2 AND label_source = 'vlm'`
const REQUEUE_ASSET_SQL = `UPDATE assets SET index_status = 'queued'
 WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL
   AND index_status IN ('ready', 'failed')`

class LabelFailure extends Error {
  constructor(readonly code: string) {
    super(code)
  }
}

@Injectable()
export class LabelWorker {
  private readonly logger = new Logger('label')
  private running = false
  private readonly cfg: LabelConfig = resolveLabelConfig()

  constructor(
    private readonly db: Db,
    private readonly storage: StorageService,
    private readonly jobs: LabelJobService,
    private readonly captions: CaptionClient
  ) {}

  /** 单轮处理条数；running 重入直接返回 0。 */
  async scanOnce(): Promise<number> {
    if (this.running) return 0
    this.running = true
    let done = 0
    try {
      for (let i = 0; i < MAX_PER_SCAN; i++) {
        const job = await this.jobs.claimOne(MAX_PER_SCAN)
        if (!job) break
        await this.processRow(job)
        done++
      }
    } finally {
      this.running = false
    }
    return done
  }

  private async processRow(job: LabelJob): Promise<void> {
    const h = job.household_id
    const assetId = job.asset_id

    // 用户 / 脚本文字是锁定态：不调 VLM、不出网、不改 search_text。
    if (job.label_source === 'user' || job.label_source === 'manual') {
      await this.jobs.finish(job.id, h, 'user_label')
      this.logger.log(`label_skip asset=${assetId} reason=user_label`)
      return
    }

    try {
      this.guardL0(job)
      let bytes: Buffer
      try {
        bytes = await this.storage.readByKey(job.l0_key as string)
      } catch {
        throw new LabelFailure('L0_MISSING')
      }

      let result: CaptionResult
      try {
        result = await this.captions.caption(bytes, h, randomUUID())
      } catch (err) {
        throw new LabelFailure(this.mapCaptionError(err))
      }

      // 唯一装配点：不另写拼接/限长；类型错转任务失败码，不是静默丢弃。
      let label: BuiltLabel | null
      try {
        label = buildSearchText(result.caption, result.tags)
      } catch {
        throw new LabelFailure('INVALID_VLM_OUTPUT')
      }
      if (!label) {
        await this.jobs.finish(job.id, h, 'empty_label')
        this.logger.log(`label_skip asset=${assetId} reason=empty_label`)
        return
      }

      await this.writeBack(h, assetId, label)
      await this.jobs.finish(job.id, h, null)

      // ai-service 自报的 name 是 'openai-compat'（连字符），此前白名单只写了
      // 'openai_compat'（下划线），于是真接上供应商后日志仍记成 provider=unknown，
      // 反而比 mock 更难判断。两种写法都接受，且不重写原值。
      const provider =
        result.provider === 'mock' ||
        result.provider === 'openai-compat' ||
        result.provider === 'openai_compat'
          ? result.provider
          : 'unknown'
      this.logger.log(
        `label_ok asset=${assetId} caption_len=${label.text.length} tags_count=${label.tags.length} provider=${provider} ms=${result.ms}`
      )
    } catch (err) {
      const code = err instanceof LabelFailure ? err.code : 'UPSTREAM_ERROR'
      const attempts = Number(job.attempts) + 1
      const delayMs = BACKOFF_BASE_MS * Math.pow(2, Number(job.attempts))
      await this.jobs.fail(job.id, h, code, new Date(Date.now() + delayMs))
      this.logger.log(`label_fail asset=${assetId} code=${code} attempts=${attempts}`)
      if (attempts < Number(job.max_attempts)) {
        this.logger.log(`label_retry asset=${assetId} attempts=${attempts}`)
      }
    }
  }

  /** 出网前防御性断言：只有有效 L0 键且长边 ≤1024 才放行。绝不缩放/重编码/读别层。 */
  private guardL0(job: LabelJob): void {
    const w = Number(job.l0_w || 0)
    const h = Number(job.l0_h || 0)
    if (!job.l0_key || !Number.isFinite(w) || !Number.isFinite(h) || w <= 0 || h <= 0) {
      throw new LabelFailure('L0_MISSING')
    }
    if (Math.max(w, h) > MAX_L0_EDGE) throw new LabelFailure('L0_TOO_LARGE')
  }

  /** 回写在独立事务内；mock 档逐字段不碰 embedding / index_status。 */
  private async writeBack(h: string, assetId: string, label: BuiltLabel): Promise<void> {
    await this.db.tx(async (q) => {
      await q(WRITE_BACK_SQL, [assetId, h, label.text])
      if (this.cfg.index_mode === 'real') {
        await q(CLEAR_EMBEDDING_SQL, [assetId, h])
        await q(REQUEUE_ASSET_SQL, [assetId, h])
      }
    })
  }

  /** 只把错误映射成枚举码；exception message 可能夹带模型输出，绝不外泄。 */
  private mapCaptionError(err: unknown): string {
    const code = err instanceof ApiError ? err.code : ''
    if (code === 'CAPTION_TIMEOUT') return 'UPSTREAM_TIMEOUT'
    if (code === 'CAPTION_RATE_LIMITED') return 'RATE_LIMITED'
    if (code === 'INVALID_VLM_OUTPUT') return 'INVALID_VLM_OUTPUT'
    return 'UPSTREAM_ERROR'
  }
}
