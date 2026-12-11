import { Body, Controller, Get, Param, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, optString, reqString } from '../common/http'
import { ConversationService } from './conversation.service'

@Controller('v1/dialog')
@UseGuards(SessionGuard, MemberGuard)
export class ConversationController {
  constructor(private readonly conversation: ConversationService) {}

  /** 文字/语音唯一检索入口；input_modality 只影响 ASR 前置，不参与检索分支 */
  @Post('query')
  query(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const text = reqString(b, 'text', 512)
    const topK = b.top_k === undefined ? 5 : Number(b.top_k)
    if (!Number.isInteger(topK) || topK < 1 || topK > 10) {
      throw badRequest('INVALID_ARGUMENT', 'top_k 必须是 1..10')
    }
    optString(b, 'input_modality', 16) // 只做校验，不参与任何分支
    const ctx = ctxOf(req)
    return this.conversation.query(ctx.householdId, ctx.userId!, text, topK)
  }

  @Get(':turnId')
  turn(@Req() req: CtxRequest, @Param('turnId') turnId: string) {
    return this.conversation.turn(ctxOf(req).householdId, turnId)
  }
}
