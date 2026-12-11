/**
 * label.controller.ts — 打标任务的可观测与人工重试
 *
 * household_id 只从 ctxOf(req) 派生（SessionGuard），返回体**无任何文字字段**：
 * 运维看到的是状态与计数，不是家庭的私事内容。
 */
import { Controller, Get, Logger, Param, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { conflict, notFound } from '../common/http'
import { LabelJobService } from './label-job.service'

@Controller('v1/assets')
export class LabelController {
  private readonly logger = new Logger('label')

  constructor(private readonly jobs: LabelJobService) {}

  @Get(':assetId/label-job')
  @UseGuards(SessionGuard, MemberGuard)
  async status(@Req() req: CtxRequest, @Param('assetId') assetId: string) {
    const view = await this.jobs.statusOf(assetId, ctxOf(req).householdId)
    if (!view) throw notFound('LABEL_JOB_NOT_FOUND', '打标任务不存在')
    return view
  }

  @Post(':assetId/label-job/retry')
  @UseGuards(SessionGuard, MemberGuard)
  async retry(@Req() req: CtxRequest, @Param('assetId') assetId: string) {
    const view = await this.jobs.retry(assetId, ctxOf(req).householdId)
    if (!view) throw conflict('LABEL_JOB_NOT_RETRYABLE', '只有 failed 状态的任务可以重试')
    this.logger.log(`label_retry asset=${assetId} attempts=0`)
    return view
  }
}
