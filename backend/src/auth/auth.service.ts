/**
 * auth.service.ts — 微信登录与会话
 *
 * 两种模式：
 *   WECHAT_MOCK !== 'false'：openid 由 code 派生（本地/CI 用，不碰微信服务器）
 *   WECHAT_MOCK = 'false'：走 jscode2session，需要 WX_APPID / WX_SECRET
 *
 * 首次登录建「用户 + 家庭 + 成员」。家庭不叫 tenant：归属锚点是 household_id，
 * 设备不是归属锚点，换设备不影响照片归属。
 */
import { Injectable } from '@nestjs/common'
import { createHash, randomUUID } from 'node:crypto'
import { Db } from '../common/db'
import { ApiError, badRequest } from '../common/http'
import { signSession, verifyToken } from '../common/tokens'

interface SessionOut {
  token: string
  refresh_token: string
  expires_in: number
  user_id: string
  household_id: string
}

@Injectable()
export class AuthService {
  constructor(private readonly db: Db) {}

  async loginWithCode(code: string): Promise<SessionOut> {
    const openid = await this.openidOf(code)

    const existing = await this.db.one<{ user_id: string; household_id: string }>(
      `SELECT u.id AS user_id, m.household_id
         FROM users u JOIN members m ON m.user_id = u.id
        WHERE u.openid = $1
        ORDER BY m.created_at ASC LIMIT 1`,
      [openid]
    )

    const ids = existing ?? (await this.createAccount(openid))
    const tokens = signSession(ids.user_id, ids.household_id)
    return { ...tokens, user_id: ids.user_id, household_id: ids.household_id }
  }

  async refresh(refreshToken: string): Promise<SessionOut> {
    let claims: { sub: string; hh: string; typ: string }
    try {
      claims = verifyToken(refreshToken as any, 'refresh') as any
    } catch {
      throw new ApiError(401, 'REFRESH_INVALID', '刷新令牌无效或已过期')
    }
    const member = await this.db.one<{ household_id: string }>(
      'SELECT household_id FROM members WHERE user_id = $1 AND household_id = $2',
      [claims.sub, claims.hh]
    )
    if (!member) throw new ApiError(401, 'MEMBER_REVOKED', '成员已不在该家庭')

    const tokens = signSession(claims.sub, claims.hh)
    return { ...tokens, user_id: claims.sub, household_id: claims.hh }
  }

  private async createAccount(openid: string) {
    const userId = randomUUID()
    const householdId = randomUUID()
    return this.db.tx(async (q) => {
      await q('INSERT INTO users (id, openid) VALUES ($1, $2)', [userId, openid])
      await q('INSERT INTO households (id, name) VALUES ($1, $2)', [householdId, '我的家'])
      await q('INSERT INTO members (id, household_id, user_id, role) VALUES ($1, $2, $3, $4)', [
        randomUUID(),
        householdId,
        userId,
        'owner'
      ])
      return { user_id: userId, household_id: householdId }
    })
  }

  private async openidOf(code: string): Promise<string> {
    if (String(process.env.WECHAT_MOCK) !== 'false') {
      // 固定 code 得到固定 openid —— 测试可重复，也不用把真 appid 塞进 CI
      return 'mock_' + createHash('sha256').update(code).digest('hex').slice(0, 24)
    }

    const appid = process.env.WX_APPID
    const secret = process.env.WX_SECRET
    if (!appid || !secret) throw badRequest('WECHAT_NOT_CONFIGURED', '未配置 WX_APPID / WX_SECRET')

    const url =
      'https://api.weixin.qq.com/sns/jscode2session' +
      `?appid=${encodeURIComponent(appid)}&secret=${encodeURIComponent(secret)}` +
      `&js_code=${encodeURIComponent(code)}&grant_type=authorization_code`

    const res = await fetch(url)
    const body = (await res.json()) as { openid?: string; errcode?: number; errmsg?: string }
    if (!body.openid) {
      throw new ApiError(401, 'WECHAT_LOGIN_FAILED', body.errmsg || `微信登录失败(${body.errcode})`)
    }
    return body.openid
  }
}
