import { Controller, Get, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { HouseholdService } from './household.service'

@Controller('v1/households')
@UseGuards(SessionGuard, MemberGuard)
export class HouseholdController {
  constructor(private readonly households: HouseholdService) {}

  /**
   * 家庭摘要（显示轮询链路）。
   * `MemberGuard` 是这条链路的第一道必要成本：被移除者的下一次轮询就必须 401，
   * 不能等到令牌过期（PRD §5.1 第 4 行 ≤3s）。
   */
  @Get('me')
  me(@Req() req: CtxRequest) {
    const ctx = ctxOf(req)
    return this.households.summary(ctx.householdId, ctx.userId)
  }
}
