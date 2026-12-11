/**
 * member.controller.ts — 家庭成员接口（T24）
 *
 * 守卫组合有两处刻意不同，别"统一"掉：
 *   - `join` **只挂 SessionGuard**：刚退出/被解散的人还没有活跃成员行，
 *     挂 MemberGuard 会让他连"加入新家庭"这一步都进不去（死锁式体验）。
 *     身份取令牌 sub（是谁），归属取邀请码（加到哪家），两者都不是客户端可填的字段。
 *   - 其余全部 `SessionGuard + MemberGuard`：先验令牌，再验活跃成员行。
 *     顺序不能反 —— MemberGuard 依赖 SessionGuard 写好的 `ctx.userId/householdId`。
 *
 * 非户主的界面里没有邀请/移除入口（PRD §5.1 第 5 行「入口不存在」）；
 * 但入口不存在不等于接口安全：这一层仍然 403（service 的 `assertOwner`），
 * 因为客户端可以绕过界面直接发请求。
 */
import { Body, Controller, Delete, Get, HttpCode, Param, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf, memberActorOf } from '../common/auth'
import { asObject, badRequest, optString, reqString, requestIp } from '../common/http'
import { MemberService } from './member.service'
import { INVITE_CODE_LEN, INVITE_CODE_RE } from './member.types'

const UUID_RE = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i

@Controller('v1/members')
export class MemberController {
  constructor(private readonly members: MemberService) {}

  /** 成员列表「n/8」与「谁」 */
  @Get()
  @UseGuards(SessionGuard, MemberGuard)
  list(@Req() req: CtxRequest) {
    const ctx = ctxOf(req)
    return this.members.list(ctx.householdId, ctx.userId as string)
  }

  /** 生成邀请码（仅户主） */
  @Post('invites')
  @HttpCode(200)
  @UseGuards(SessionGuard, MemberGuard)
  invite(@Req() req: CtxRequest) {
    const ctx = ctxOf(req)
    return this.members.invite(ctx.householdId, memberActorOf(ctx))
  }

  /**
   * 凭邀请码加入家庭。
   * body 不允许出现 household_id（`NoHouseholdIdGuard` 全局拦截），归属只来自邀请码。
   */
  @Post('join')
  @HttpCode(200)
  @UseGuards(SessionGuard)
  join(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const code = reqString(b, 'code', INVITE_CODE_LEN).trim()
    if (!INVITE_CODE_RE.test(code)) throw badRequest('INVALID_ARGUMENT', '邀请码是 6 位数字')
    return this.members.join(
      ctxOf(req).userId as string,
      code,
      optString(b, 'display_name', 64),
      requestIp(req)
    )
  }

  /** 移除成员（仅户主；不能移除户主自己） */
  @Delete(':userId')
  @UseGuards(SessionGuard, MemberGuard)
  remove(@Req() req: CtxRequest, @Param('userId') userId: string) {
    if (!UUID_RE.test(userId)) throw badRequest('INVALID_ARGUMENT', 'userId 必须是 uuid')
    const ctx = ctxOf(req)
    return this.members.remove(ctx.householdId, memberActorOf(ctx), userId)
  }

  /** 本人退出（户主不行：只能转移或解散） */
  @Post('leave')
  @HttpCode(200)
  @UseGuards(SessionGuard, MemberGuard)
  leave(@Req() req: CtxRequest) {
    const ctx = ctxOf(req)
    return this.members.leave(ctx.householdId, ctx.userId as string)
  }

  /** 户主转移 */
  @Post('owner')
  @HttpCode(200)
  @UseGuards(SessionGuard, MemberGuard)
  transferOwner(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const target = reqString(b, 'user_id', 64)
    if (!UUID_RE.test(target)) throw badRequest('INVALID_ARGUMENT', 'user_id 必须是 uuid')
    const ctx = ctxOf(req)
    return this.members.transferOwner(ctx.householdId, memberActorOf(ctx), target)
  }

  /** 解散家庭（仅户主） */
  @Post('dissolve')
  @HttpCode(200)
  @UseGuards(SessionGuard, MemberGuard)
  dissolve(@Req() req: CtxRequest) {
    const ctx = ctxOf(req)
    return this.members.dissolve(ctx.householdId, memberActorOf(ctx))
  }
}
