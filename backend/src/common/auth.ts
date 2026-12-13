/**
 * auth.ts — 鉴权守卫 + 请求上下文
 *
 * 会话接口：Authorization: Bearer <session_jwt>
 * 设备接口：Authorization: Device <device_jwt>
 *
 * 三层判据，别混：
 *   1. `SessionGuard` 只验**令牌签名**（"你是谁"），不查库、不开销；
 *   2. `MemberGuard` 每请求查**活跃成员行**（"你现在还算这家人吗"）—— 这是授权判据；
 *   3. `DeviceGuard` 只验设备令牌（设备不走成员表，一台设备恒属一户）。
 *
 * 为什么第 2 层必须每请求查库：令牌里的 `hh` 是签发那一刻的事实，
 * 会话 TTL 30 分钟，而"移除成员"必须**≤3s 生效**（PRD §5.1 第 4 行）。
 * 只验签名等于把"移除"这条产品承诺推后到令牌过期。
 */
import { CanActivate, ExecutionContext, Injectable } from '@nestjs/common'
import type { Request } from 'express'
import type { MemberRole } from '../household/household.types'
import { Db } from './db'
import { unauthorized } from './http'
import { SessionClaims, DeviceClaims, verifyToken } from './tokens'

export interface AppCtx {
  kind: 'session' | 'device'
  householdId: string
  userId?: string
  deviceId?: string
  /** `members.id`：由 MemberGuard 填充（设备上下文为空） */
  memberId?: string
  /** 成员身份：由 MemberGuard 每请求查库填充，**不来自令牌**（规则 R2） */
  role?: MemberRole
}

export type CtxRequest = Request & { ctx: AppCtx; traceId?: string }

export function ctxOf(req: unknown): AppCtx {
  const ctx = (req as CtxRequest).ctx
  if (!ctx) throw unauthorized('NO_CONTEXT', '缺少请求上下文')
  return ctx
}

/**
 * 从请求上下文取出服务层需要的身份。
 *
 * 只给 `SessionGuard + MemberGuard` 之后的处理器用：那时 `role` 一定已由数据库
 * 那一行填好。拿不到就说明守卫漏挂了 —— 宁可 401，也不能默认成 member/owner。
 */
export function memberActorOf(ctx: AppCtx): { userId: string; role: MemberRole } {
  if (ctx.kind !== 'session' || !ctx.userId || !ctx.role) {
    throw unauthorized('MEMBER_CONTEXT_MISSING', '缺少成员身份，请重新登录')
  }
  return { userId: ctx.userId, role: ctx.role }
}

function bearer(req: Request, scheme: string): string | null {
  const raw = req.header('authorization') || ''
  const m = raw.match(/^(\w+)\s+(.+)$/)
  if (!m) return null
  if (m[1].toLowerCase() !== scheme.toLowerCase()) return null
  return m[2]
}

@Injectable()
export class SessionGuard implements CanActivate {
  canActivate(context: ExecutionContext): boolean {
    const req = context.switchToHttp().getRequest<CtxRequest>()
    const token = bearer(req, 'Bearer')
    if (!token) throw unauthorized()
    try {
      const claims = verifyToken<SessionClaims>(token, 'session')
      req.ctx = { kind: 'session', userId: claims.sub, householdId: claims.hh }
      return true
    } catch {
      throw unauthorized('TOKEN_EXPIRED', '会话已过期，请刷新')
    }
  }
}

/**
 * MemberGuard — 「你还算这家人吗」的唯一执行点（规则 R1）。
 *
 * 每请求一条
 * `SELECT id, role FROM members WHERE user_id=$1 AND household_id=$2 AND left_at IS NULL`。
 * 走 `members_active_idx`（`household_id, created_at WHERE left_at IS NULL`）扫描，
 * 且 user_id + token.hh 双条件是 0 串户的硬边界：多活跃户下一个人可以同时属于多个户，
 * R5 的 `members_one_active_household_idx` 已按产品决策 DROP，不能再靠那个唯一索引。
 *
 * 设备上下文直接放行：设备不走成员表（一台设备恒属一户，归属由 `devices.household_id`
 * 与设备令牌共同证明，解绑即失效）。
 */
@Injectable()
export class MemberGuard implements CanActivate {
  constructor(private readonly db: Db) {}

  async canActivate(context: ExecutionContext): Promise<boolean> {
    const req = context.switchToHttp().getRequest<CtxRequest>()
    const ctx = req.ctx
    if (!ctx) throw unauthorized('NO_CONTEXT', '缺少请求上下文')
    if (ctx.kind !== 'session' || !ctx.userId) return true

    const row = await this.db.one<{ id: string; role: string }>(
      `SELECT id, role FROM members
        WHERE user_id = $1 AND household_id = $2 AND left_at IS NULL`,
      [ctx.userId, ctx.householdId]
    )
    if (!row) throw unauthorized('MEMBER_REVOKED', '你已不在该家庭，请重新登录')

    ctx.memberId = row.id
    ctx.role = row.role === 'owner' ? 'owner' : 'member'
    return true
  }
}

@Injectable()
export class DeviceGuard implements CanActivate {
  canActivate(context: ExecutionContext): boolean {
    const req = context.switchToHttp().getRequest<CtxRequest>()
    const token = bearer(req, 'Device')
    if (!token) throw unauthorized('DEVICE_UNAUTHENTICATED', '缺少设备令牌')
    try {
      const claims = verifyToken<DeviceClaims>(token, 'device')
      req.ctx = { kind: 'device', householdId: claims.hh, deviceId: claims.did }
      return true
    } catch {
      throw unauthorized('DEVICE_TOKEN_INVALID', '设备令牌无效或已过期')
    }
  }
}
