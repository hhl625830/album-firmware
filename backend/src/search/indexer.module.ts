/**
 * indexer.module.ts — 索引扫描定时器
 *
 * 只在 INDEX_MODE=real 时起定时器；mock 模式连一个 interval 都不注册，
 * 既省资源，也保证既有 e2e 里没有任何后台任务干扰时序。
 * import SearchModule（而非重复 provide EmbeddingClient）—— 熔断状态全进程一份。
 */
import { Logger, Module, OnModuleDestroy, OnModuleInit } from '@nestjs/common'
import { SearchModule } from './search.module'
import { IndexerService } from './indexer.service'

const DEFAULT_SCAN_MS = 5000

@Module({
  imports: [SearchModule],
  providers: [IndexerService],
  exports: [IndexerService]
})
export class IndexerModule implements OnModuleInit, OnModuleDestroy {
  private readonly logger = new Logger('indexer')
  private timer: ReturnType<typeof setInterval> | null = null

  constructor(private readonly indexer: IndexerService) {}

  onModuleInit(): void {
    if (String(process.env.INDEX_MODE || 'mock').trim().toLowerCase() !== 'real') return
    /*
     * 起定时器之前先对账一次：mock → real 切档后的首批存量资产就靠这一步回到 queued，
     * 而不是等 5 分钟后第一轮对账。失败不阻断启动（对账本身是可重入的）。
     */
    void this.indexer.reconcile()
    const raw = Number(process.env.INDEX_SCAN_MS || DEFAULT_SCAN_MS)
    const ms = Number.isFinite(raw) && raw > 0 ? raw : DEFAULT_SCAN_MS
    this.logger.log(`indexer_started interval_ms=${ms}`)
    this.timer = setInterval(() => {
      this.indexer.scanOnce().catch((err) => {
        this.logger.error(`indexer_scan_failed err=${(err as Error)?.message ?? String(err)}`)
      })
    }, ms)
    // 定时器不该阻止进程退出（关闭钩子会清它，但异常退出时 unref 更稳）
    this.timer.unref()
  }

  onModuleDestroy(): void {
    if (this.timer) clearInterval(this.timer)
    this.timer = null
  }
}
