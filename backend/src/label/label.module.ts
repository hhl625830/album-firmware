/**
 * label.module.ts — 打标 worker 的定时器宿主（照 indexer.module.ts 的形态）
 *
 * 与 indexer 的一处关键差异：LABEL_ENABLED=false 时**连 interval 都不注册**，
 * 这样既有 mock e2e 的时序完全不被后台任务打扰；打标验收与生产显式打开。
 * 定时器 unref()，不阻止进程退出；关闭钩子清 timer。
 *
 * 配置在模块装配时解析一次，非法值（LABEL_SCAN_MS / INDEX_MODE 等）直接让
 * Nest DI 失败、进程退出，绝不静默退化成「默认值继续跑」。
 */
import { Logger, Module, OnModuleDestroy, OnModuleInit } from '@nestjs/common'
import { lastAttestation } from '../common/ai-attest'
import { CaptionClient } from './caption-client'
import { LabelController } from './label.controller'
import { LabelJobService } from './label-job.service'
import { resolveLabelConfig } from './label.types'
import { LabelWorker } from './label.worker'

@Module({
  controllers: [LabelController],
  providers: [CaptionClient, LabelJobService, LabelWorker],
  exports: [LabelJobService, LabelWorker]
})
export class LabelModule implements OnModuleInit, OnModuleDestroy {
  private readonly logger = new Logger('label')
  private timer: ReturnType<typeof setInterval> | null = null

  constructor(private readonly worker: LabelWorker) {}

  onModuleInit(): void {
    const cfg = resolveLabelConfig()
    // 后端自身没有 VLM_PROVIDER 这个变量（它属于 ai-service），此前读 process.env 永远
    // 得到 'mock'，运维看到这行会误判成「没接真供应商」。真实值取启动期 attest 的结果。
    const provider = lastAttestation()?.actual.caption ?? 'unknown'
    // 日志契约（§4.1）：只记计数/枚举，不含 caption / tags / household_id。
    this.logger.log(
      `label_ready enabled=${cfg.enabled} scan_ms=${cfg.scan_ms} provider=${provider} index_mode=${cfg.index_mode}`
    )
    if (!cfg.enabled) return

    this.timer = setInterval(() => {
      this.worker.scanOnce().catch(() => {
        // 只记枚举码：exception message 可能夹带模型输出片段。
        this.logger.error('label_scan_failed code=WORKER_ERROR')
      })
    }, cfg.scan_ms)
    this.timer.unref()
  }

  onModuleDestroy(): void {
    if (this.timer) clearInterval(this.timer)
    this.timer = null
  }
}
