/**
 * privacy.controller.ts — 地点索引授权端点（2 个新接口）
 *
 * 独立端点，**不并入 `/v1/households/me`**：/me 是 2/6/14/30s 的显示轮询链路，
 * 隐私状态不该随秒级轮询出网（架构 §3.3）。
 *
 * 角色：读=任一活跃成员；写=仅户主。判据来自 MemberGuard 每请求查到的 role，
 * 不来自令牌、更不来自 body。body 里的 household_id 由全局 NoHouseholdIdGuard 拦 400。
 */
import { Body, Controller, Get, HttpCode, Put, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf, memberActorOf } from '../common/auth'
import { asObject, badRequest } from '../common/http'
import { PrivacyService } from './privacy.service'

/** 与 reqPositiveInt 同口径，但允许 0（epoch 从 0 开始） */
function optionalEpoch(body: Record<string, any>): number | null {
  const raw = body.client_epoch
  if (raw === undefined || raw === null) return null
  if (typeof raw !== 'number' || !Number.isSafeInteger(raw) || raw < 0) {
    throw badRequest('INVALID_ARGUMENT', 'client_epoch 必须是非负整数')
  }
  return raw
}

@Controller('v1/households')
@UseGuards(SessionGuard, MemberGuard)
export class PrivacyController {
  constructor(private readonly privacy: PrivacyService) {}

  @Get('privacy')
  get(@Req() req: CtxRequest) {
    return this.privacy.get(ctxOf(req).householdId)
  }

  /** 切换 + 关闭时清空（同一事务）。重复 PUT false → cleared=0、epoch 不变。 */
  @Put('privacy')
  @HttpCode(200)
  set(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    if (typeof b.place_index_enabled !== 'boolean') {
      throw badRequest('INVALID_ARGUMENT', 'place_index_enabled 必须是 boolean')
    }
    const ctx = ctxOf(req)
    return this.privacy.setEnabled(
      ctx.householdId,
      memberActorOf(ctx),
      b.place_index_enabled,
      optionalEpoch(b)
    )
  }
}
