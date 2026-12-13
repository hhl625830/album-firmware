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
import { Body, Controller, Delete, Get, HttpCode, Param, Post, Put, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf, memberActorOf } from '../common/auth'
import { asObject, badRequest, optString, reqString, requestIp } from '../common/http'
import { AuthService } from '../auth/auth.service'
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

/**
 * T12 · 最小成员加入（三个新端点之一/二）。
 *
 * 路由前缀刻意用 `v1/households`（与 `GET /v1/households/me` 同前缀但不同方法/路径），
 * 因为设计契约写的是这个前缀；与既有 `v1/members/*` 治理路由并存、互不删改。
 *
 * 签发挂 SessionGuard + MemberGuard：role 由 MemberGuard 每请求查库得到（不来自令牌），
 * 非 owner 在 service 里被 403 NOT_OWNER 拒绝。
 * 接受只挂 SessionGuard：被移除/空壳户的人还没有活跃成员行，挂 MemberGuard 会死锁 ——
 * 身份取令牌 sub，归属取邀请码，两者都不由客户端填。
 */
@Controller('v1/households')
export class HouseholdInviteController {
  constructor(private readonly members: MemberService) {}

  /** 签发成员邀请码（仅 owner，201） */
  @Post('invites')
  @HttpCode(201)
  @UseGuards(SessionGuard, MemberGuard)
  invite(@Req() req: CtxRequest) {
    const ctx = ctxOf(req)
    return this.members.issueInvite(ctx.householdId, memberActorOf(ctx))
  }

  /** 凭码加入并重签会话（200）；body 出现 household_id 由全局 NoHouseholdIdGuard 拦成 400 */
  @Post('invites/:code/accept')
  @HttpCode(200)
  @UseGuards(SessionGuard)
  accept(@Req() req: CtxRequest, @Param('code') code: string) {
    if (!INVITE_CODE_RE.test(code)) throw badRequest('INVALID_ARGUMENT', '邀请码是 6 位数字')
    return this.members.acceptInvite(ctxOf(req).userId as string, code)
  }
}

/** T12 · 一次性码仲裁（三个新端点之三）：供 bind 页一个输入框分流，前端不猜码类型 */
@Controller('v1/claim')
export class ClaimResolveController {
  constructor(private readonly members: MemberService) {}

  @Post('resolve')
  @HttpCode(200)
  @UseGuards(SessionGuard)
  async resolve(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const code = reqString(b, 'code', INVITE_CODE_LEN)
    return { kind: await this.members.resolveCode(code) }
  }
}

/**
 * 多活跃户：列户 / 切户 / 改名。
 *
 * 前两条**只挂 SessionGuard**：当前 token 可能指向一个已被移除的户，
 * 挂 MemberGuard 会让人连"看看我属于哪些家 / 切到有效的家"都进不去（死锁式体验）。
 * 切户是唯一合法需要客户端指定户号的接口，字段名用 `target_household_id` ——
 * 全局 NoHouseholdIdGuard 精确匹配 household_id/householdId，不会误拦，防线零削弱。
 */
@Controller('v1/households')
export class MyHouseholdsController {
  constructor(
    private readonly members: MemberService,
    private readonly auth: AuthService
  ) {}

  /** 列出我的所有活跃户（不按 token.hh 过滤——否则正好把"其它家"藏掉） */
  @Get('mine')
  @UseGuards(SessionGuard)
  mine(@Req() req: CtxRequest) {
    return this.members.myHouseholds(ctxOf(req).userId as string)
  }

  /** 切换当前户：只改用户级偏好 + 重签 token，旧 token 对旧户继续有效 */
  @Post('switch')
  @HttpCode(200)
  @UseGuards(SessionGuard)
  switch(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const target = reqString(b, 'target_household_id', 64)
    if (!UUID_RE.test(target)) throw badRequest('INVALID_ARGUMENT', 'target_household_id 必须是 uuid')
    return this.auth.switchHousehold(ctxOf(req).userId as string, target)
  }

  /** 改名：仅 owner；走 MemberGuard 取库里的真实角色，不信令牌 */
  @Put('me/name')
  @UseGuards(SessionGuard, MemberGuard)
  rename(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const name = reqString(b, 'name', 64).trim()
    if (!name) throw badRequest('INVALID_ARGUMENT', 'name 不能是空白')
    const ctx = ctxOf(req)
    return this.members.renameHousehold(ctx.householdId, memberActorOf(ctx), name)
  }
}
