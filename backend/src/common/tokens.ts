/**
 * tokens.ts — 三种令牌，一种签名密钥，按 typ 区分用途
 *
 * 会话 / 刷新 / 设备三者互不通用：小程序拿会话 token 调不了设备接口，
 * 设备拿 Device token 也调不了业务接口 —— 这是 §4.1 鉴权分层的实际落法。
 *
 * MQTT 加速器增加两类声明（架构 §2.2）：
 *   - signDevice() 扩展 iss / acl，供 EMQX 做设备订阅白名单；
 *   - signService() 签发后端 publish 用的短效凭证。
 * verifyToken() 仍只校验 typ —— 旧 token 没有新 claim 也继续有效。
 */
import jwt from 'jsonwebtoken'
import { mqttTopicPrefix, nudgeTopic } from '../mqtt/mqtt.config'

export type TokenType = 'session' | 'refresh' | 'device' | 'service'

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
  /** MQTT 新增声明；可选是为了让历史 token 继续通过类型校验 */
  iss?: string
  acl?: { sub: string[]; pub: string[] }
  iat: number
  exp: number
}

export interface ServiceClaims {
  typ: 'service'
  did: string
  iss: string
  acl: { sub: string[]; pub: string[] }
  iat: number
  exp: number
}

/** Service JWT 生命周期：连接期内复用，过期前 30s 重签 */
export const SERVICE_JWT_TTL_S = 300
export const SERVICE_JWT_RENEW_MARGIN_S = 30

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

/**
 * 设备凭证：在原形状上追加 iss / acl，不改变 typ、did、hh 与 TTL。
 * acl.sub 写死该设备自己的 nudge topic —— 即使对方伪造 username 也订不到别人的消息。
 */
export function signDevice(deviceId: string, householdId: string) {
  return {
    token: jwt.sign(
      {
        typ: 'device',
        did: deviceId,
        hh: householdId,
        iss: 'album',
        acl: { sub: [nudgeTopic(deviceId)], pub: [] }
      },
      secret(),
      { expiresIn: deviceTtl() }
    ),
    expires_in: deviceTtl()
  }
}

/** 后端 MQTT publish 专用短效凭证；与 EMQX 共用 JWT_SECRET（不再引入第二把密钥） */
export function signService(): string {
  return jwt.sign(
    {
      typ: 'service',
      did: 'album-backend',
      iss: 'album',
      acl: { sub: [], pub: [`${mqttTopicPrefix()}/+/cmd-nudge`] }
    },
    secret(),
    { expiresIn: SERVICE_JWT_TTL_S }
  )
}

/** 校验失败一律抛 → 由调用方转 401，不在这里决定状态码 */
export function verifyToken<T extends SessionClaims | DeviceClaims | ServiceClaims>(
  token: string,
  typ: TokenType
): T {
  const claims = jwt.verify(token, secret()) as any
  if (claims.typ !== typ) throw new Error(`token 类型不符：期望 ${typ}，实际 ${claims.typ}`)
  return claims as T
}

/** 测试用：签发一个即将过期的 token */
export function signRaw(payload: object, expiresIn: number) {
  return jwt.sign(payload, secret(), { expiresIn })
}
