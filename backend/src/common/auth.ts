/**
 * auth.ts — 鉴权守卫 + 请求上下文
 *
 * 会话接口：Authorization: Bearer <session_jwt>
 * 设备接口：Authorization: Device <device_jwt>
 */
import { CanActivate, ExecutionContext, Injectable } from '@nestjs/common'
import type { Request } from 'express'
import { unauthorized } from './http'
import { SessionClaims, DeviceClaims, verifyToken } from './tokens'

export interface AppCtx {
  kind: 'session' | 'device'
  householdId: string
  userId?: string
  deviceId?: string
}

export type CtxRequest = Request & { ctx: AppCtx; traceId?: string }

export function ctxOf(req: unknown): AppCtx {
  const ctx = (req as CtxRequest).ctx
  if (!ctx) throw unauthorized('NO_CONTEXT', '缺少请求上下文')
  return ctx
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
