import { Controller, Get, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, SessionGuard, ctxOf } from '../common/auth'
import { HouseholdService } from './household.service'

@Controller('v1/households')
@UseGuards(SessionGuard)
export class HouseholdController {
  constructor(private readonly households: HouseholdService) {}

  @Get('me')
  me(@Req() req: CtxRequest) {
    return this.households.summary(ctxOf(req).householdId)
  }
}
