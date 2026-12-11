/**
 * dedup.controller.ts — A06 感知哈希候选组 HTTP 入口。
 *
 * 只读接口：返回同户候选组、组内最大汉明距离、保留建议与可回收空间。
 * 不提供自动删除/批量删除入口；用户确认删除复用既有 DELETE /v1/assets/{id}。
 */
import { Controller, Get, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { DedupService } from './dedup.service'

@Controller('v1/assets')
@UseGuards(SessionGuard, MemberGuard)
export class DedupController {
  constructor(private readonly dedup: DedupService) {}

  @Get('duplicate-candidates')
  async candidates(@Req() req: CtxRequest) {
    return this.dedup.list(ctxOf(req).householdId)
  }
}
