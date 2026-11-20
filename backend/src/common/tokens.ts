/**
 * tokens.ts — 三种令牌，一种签名密钥，按 typ 区分用途
 *
 * 会话 / 刷新 / 设备三者互不通用：小程序拿会话 token 调不了设备接口，
 * 设备拿 Device token 也调不了业务接口 —— 这是 §4.1 鉴权分层的实际落法。
 */
import jwt from 'jsonwebtoken'

export type TokenType = 'session' | 'refresh' | 'device'

export interface SessionClaims {
  typ: 'session'
  sub: string // user_id
  hh: string // household_id
  iat: number
  exp: number
}

export interface DeviceClaims {
  typ: 'device'
  did: string // device_id
  hh: string
  iat: number
  exp: number
}

const secret = () => process.env.JWT_SECRET || 'dev-secret-change-me'
const sessionTtl = () => Number(process.env.SESSION_TTL_S || 1800)
const refreshTtl = () => Number(process.env.REFRESH_TTL_S || 30 * 24 * 3600)
const deviceTtl = () => Number(process.env.DEVICE_TTL_S || 24 * 3600)

export function signSession(userId: string, householdId: string) {
  const token = jwt.sign({ typ: 'session', hh: householdId }, secret(), {
    subject: userId,
    expiresIn: sessionTtl()
  })
  const refresh = jwt.sign({ typ: 'refresh', hh: householdId }, secret(), {
    subject: userId,
    expiresIn: refreshTtl()
  })
  return { token, refresh_token: refresh, expires_in: sessionTtl() }
}

export function signDevice(deviceId: string, householdId: string) {
  return {
    token: jwt.sign({ typ: 'device', did: deviceId, hh: householdId }, secret(), {
      expiresIn: deviceTtl()
    }),
    expires_in: deviceTtl()
  }
}

/** 校验失败一律抛 → 由调用方转 401，不在这里决定状态码 */
export function verifyToken<T extends SessionClaims | DeviceClaims>(token: string, typ: TokenType): T {
  const claims = jwt.verify(token, secret()) as any
  if (claims.typ !== typ) throw new Error(`token 类型不符：期望 ${typ}，实际 ${claims.typ}`)
  return claims as T
}

/** 测试用：签发一个即将过期的 token */
export function signRaw(payload: object, expiresIn: number) {
  return jwt.sign(payload, secret(), { expiresIn })
}
