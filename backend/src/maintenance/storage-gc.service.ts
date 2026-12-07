/**
 * storage-gc.service.ts — 回收「已删照片」的对象与行。
 *
 * 为什么还要一个 GC，`AssetService.remove()` 不是已经删对象了吗：
 *   ① 删对象时磁盘 IO 失败 —— 那一刻已经回了用户「删除成功」，不能翻成 500，只能留待重试；
 *   ② 上线前的历史数据只打了 `deleted_at`，文件一个都没删（本次修复前的全部存量）。
 *
 * 留着不删等于「用户以为删了、数据还在」。对家庭照片这种敏感信息，这是要出事的：
 * 合规承诺的「可撤回删除」要求的是**物理擦除**，不是界面上看不见。它同时也是唯一
 * 能止住磁盘单调增长的地方 —— 否则盘只会涨，永远不会降。
 *
 * 保留期（默认 7 天）是给误删反悔留的窗口：这段时间记录已不可见（所有读路径都带
 * `deleted_at IS NULL`），但文件还在，运维可以人工捞回。过期即物理删除，不再回头。
 *
 * 为什么不放在请求路径里做：清一个资产的三个对象要三次 IO，批量清理几百个就是几百次，
 * 放进任何一次 HTTP 请求都会把延迟从毫秒级拖到秒级。周期任务 + 小批量（默认 200/轮）
 * 让磁盘抖动摊平，也不会一次性占满 IO。
 */
import { Injectable, Logger, OnModuleDestroy, OnModuleInit } from '@nestjs/common'
import { Db } from '../common/db'
import { StorageService } from '../common/storage'

const DEFAULT_RETENTION_DAYS = 7
const DEFAULT_INTERVAL_MS = 6 * 60 * 60 * 1000
const DEFAULT_BATCH = 200

export interface GcResult {
  scanned: number
  objects: number
  rows: number
}

@Injectable()
export class StorageGcService implements OnModuleInit, OnModuleDestroy {
  private readonly logger = new Logger('storage-gc')
  private timer: NodeJS.Timeout | null = null

  constructor(private readonly db: Db, private readonly storage: StorageService) {}

  onModuleInit(): void {
    if (String(process.env.GC_ENABLED || 'true') === 'false') {
      this.logger.log('GC_ENABLED=false，回收任务不启动')
      return
    }
    const every = Number(process.env.GC_INTERVAL_MS || DEFAULT_INTERVAL_MS)
    this.timer = setInterval(() => void this.runSafely(), every)
    // 别让一个定时器把进程钉在前台：正常退出不该被它挡住
    this.timer.unref?.()
    this.logger.log(
      `已启动：每 ${Math.round(every / 60000)} 分钟扫一次，保留期 ${this.retentionDays()} 天`
    )
  }

  onModuleDestroy(): void {
    if (this.timer) {
      clearInterval(this.timer)
      this.timer = null
    }
  }

  private retentionDays(): number {
    const n = Number(process.env.GC_RETENTION_DAYS || DEFAULT_RETENTION_DAYS)
    return Number.isFinite(n) && n >= 0 ? n : DEFAULT_RETENTION_DAYS
  }

  private async runSafely(): Promise<void> {
    try {
      const r = await this.purgeOnce()
      if (r.scanned > 0) {
        this.logger.log(
          `回收完成：扫描 ${r.scanned} 条，删对象 ${r.objects} 个，删记录 ${r.rows} 条`
        )
      }
    } catch (err: any) {
      // 周期任务抛异常会被 Nest 记成未捕获，但绝不能让进程退出
      this.logger.error(`回收失败：${err?.message || err}`)
    }
  }

  /**
   * 扫一轮。公开是为了让 e2e / 运维脚本能直接调，不必等 6 小时。
   *
   * `now` 可注入：host 上要断言「正好 7 天边界」时不能靠真实时钟。
   */
  async purgeOnce(limit = DEFAULT_BATCH, now = new Date()): Promise<GcResult> {
    const cutoff = new Date(now.getTime() - this.retentionDays() * 24 * 60 * 60 * 1000)

    const rows = await this.db.query<{ id: string; household_id: string; layers: any }>(
      `SELECT id, household_id, layers FROM assets
        WHERE deleted_at IS NOT NULL AND deleted_at < $1
        ORDER BY deleted_at ASC
        LIMIT $2`,
      [cutoff, limit]
    )

    let objects = 0
    let deletedRows = 0
    for (const row of rows) {
      const { removed, failed } = await this.storage.removeAsset(row.household_id, row.id, row.layers)
      objects += removed
      if (failed.length) {
        // 对象还在就不删记录：否则下次再也找不到这批 key，孤儿永久留在盘上
        this.logger.warn(`跳过记录 ${row.id}：还有 ${failed.length} 个对象没删掉`)
        continue
      }
      // uploads.asset_id 有外键，必须先清它
      await this.db.query(`DELETE FROM uploads WHERE asset_id = $1`, [row.id])
      await this.db.query(`DELETE FROM assets WHERE id = $1`, [row.id])
      deletedRows++
    }

    return { scanned: rows.length, objects, rows: deletedRows }
  }
}
