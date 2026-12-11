/**
 * auth.service.ts — 微信登录与会话
 *
 * 两种模式：
 *   WECHAT_MOCK !== 'false'：openid 由 code 派生（本地/CI 用，不碰微信服务器）
 *   WECHAT_MOCK = 'false'：走 jscode2session，需要 WX_APPID / WX_SECRET
 *
 * 首次登录建「用户 + 家庭 + 成员」。家庭不叫 tenant：归属锚点是 household_id，
 * 设备不是归属锚点，换设备不影响照片归属。
 *
 * ⚠️ 本文件是「移除成员」这条产品承诺的**唯一真实执行点**（规则 R-3）：
 * 登录查询里的 `AND m.left_at IS NULL` 少了它，被移除者重新登录就回到原户，
 * MemberGuard 做得再好也白费 —— 移除会变成"下次刷新前有效"。
 */
import { Injectable } from '@nestjs/common'
import { createHash, randomUUID } from 'node:crypto'
import type { MemberRole } from '../household/household.types'
import { Db } from '../common/db'
import type { QueryFn } from '../common/db'
import { ApiError, badRequest } from '../common/http'
import { signSession, verifyToken } from '../common/tokens'

interface SessionOut {
  token: string
  refresh_token: string
  expires_in: number
  user_id: string
  household_id: string
  /**
   * 该用户在此家庭是否仍是**活跃成员**（`members.left_at IS NULL`）。
   *
   * false = 已被移除 / 本人已退出 / 家庭已解散。此时令牌只证明"你是谁"，
   * 任何业务接口都会被 `MemberGuard` 挡成 401 `MEMBER_REVOKED`；
   * 客户端据这一位进"加入家庭"页（否则被移除的用户会看到一个空白相册，
   * 而没有任何解释 —— 那是比 401 更糟的体验）。
   *
   * 新增字段，老客户端忽略即行为不变（规则 R-5：所有新增字段可选）。
   */
  member_active: boolean
  /** 成员身份；member_active=false 时为 null（此时没有身份可言） */
  role: MemberRole | null
}

@Injectable()
export class AuthService {
  constructor(private readonly db: Db) {}

  async loginWithCode(code: string): Promise<SessionOut> {
    const openid = await this.openidOf(code)

    /*
     * ① 活跃成员行 —— `m.left_at IS NULL` 是硬要求，不是优化。
     * 少了这三个词，被移除者重新登录就回到原户（R-3，最高危的越权复活）。
     */
    const active = await this.db.one<{ user_id: string; household_id: string; role: string }>(
      `SELECT u.id AS user_id, m.household_id, m.role
         FROM users u JOIN members m ON m.user_id = u.id
        WHERE u.openid = $1 AND m.left_at IS NULL
        ORDER BY m.created_at ASC, m.id ASC LIMIT 1`,
      [openid]
    )
    if (active) return this.sessionOut(active.user_id, active.household_id, roleOf(active.role))

    /*
     * ② 老账号，但已无活跃成员行（被移除 / 已退出 / 家庭已解散）。
     *
     * **绝不复活旧成员行，也不自动新建家庭**：
     * 自动新建会让用户"永远走不到加入别人家的那一步"（新户的户主不能直接退出，
     * 只能解散，解散后再登录又自动新建 —— 死循环）。正确姿势是发一张
     * `member_active=false` 的令牌：它只证明身份，让 `POST /v1/members/join` 可达。
     *
     * household_id 取"最后一次待过的家"，仅用于填充令牌形状，**不是授权依据** ——
     * 授权判据永远只有 `members` 的活跃行（规则 R1）。
     */
    const known = await this.db.one<{ user_id: string; household_id: string | null }>(
      `SELECT u.id AS user_id,
              (SELECT household_id FROM members
                WHERE user_id = u.id ORDER BY created_at DESC, id DESC LIMIT 1) AS household_id
         FROM users u WHERE u.openid = $1`,
      [openid]
    )
    if (known) {
      if (known.household_id) return this.sessionOut(known.user_id, known.household_id, null)
      // 极端不一致状态：账号在、一行成员记录都没有 → 给一个空家庭，别让用户卡死
      const householdId = await this.createHouseholdFor(known.user_id)
      return this.sessionOut(known.user_id, householdId, 'owner')
    }

    /* ③ 全新账号：建用户 + 家庭 + 户主成员 */
    const ids = await this.createAccount(openid)
    return this.sessionOut(ids.user_id, ids.household_id, 'owner')
  }

  async refresh(refreshToken: string): Promise<SessionOut> {
    let claims: { sub: string; hh: string; typ: string }
    try {
      claims = verifyToken(refreshToken as any, 'refresh') as any
    } catch {
      throw new ApiError(401, 'REFRESH_INVALID', '刷新令牌无效或已过期')
    }
    /*
     * 刷新同样要过 `left_at IS NULL`：刷新令牌活 30 天，若这里不查活跃行，
     * 被移除者只要手里有一张 refresh_token 就能把会话永久续下去。
     */
    const member = await this.db.one<{ household_id: string; role: string }>(
      `SELECT household_id, role FROM members
        WHERE user_id = $1 AND household_id = $2 AND left_at IS NULL`,
      [claims.sub, claims.hh]
    )
    if (!member) throw new ApiError(401, 'MEMBER_REVOKED', '成员已不在该家庭')

    return this.sessionOut(claims.sub, claims.hh, roleOf(member.role))
  }

  private sessionOut(userId: string, householdId: string, role: MemberRole | null): SessionOut {
    const tokens = signSession(userId, householdId)
    return {
      ...tokens,
      user_id: userId,
      household_id: householdId,
      member_active: role !== null,
      role
    }
  }

  private async createAccount(openid: string) {
    const userId = randomUUID()
    return this.db.tx(async (q) => {
      await q('INSERT INTO users (id, openid) VALUES ($1, $2)', [userId, openid])
      const householdId = await insertHouseholdWithOwner(q, userId)
      return { user_id: userId, household_id: householdId }
    })
  }

  /** 给已有账号补一个空家庭（household + 户主成员），与 createAccount 的后半段共用一处 */
  private async createHouseholdFor(userId: string): Promise<string> {
    return this.db.tx((q) => insertHouseholdWithOwner(q, userId))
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

/**
 * 建「家庭 + 户主成员」两行。**role 显式写 'owner'**：
 * 迁移 `202612131200` 已经把 `members.role` 的 DEFAULT 去掉（留默认就是留一个
 * "忘了写 role 就变成户主"的坑），所以这里必须写死。
 */
async function insertHouseholdWithOwner(q: QueryFn, userId: string): Promise<string> {
  const householdId = randomUUID()
  await q('INSERT INTO households (id, name) VALUES ($1, $2)', [householdId, '我的家'])
  await q(
    `INSERT INTO members (id, household_id, user_id, role, display_name, updated_at)
     VALUES ($1, $2, $3, 'owner', '户主', now())`,
    [randomUUID(), householdId, userId]
  )
  return householdId
}

function roleOf(raw: string): MemberRole {
  return raw === 'owner' ? 'owner' : 'member'
}
