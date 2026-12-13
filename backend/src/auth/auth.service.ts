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
import { ApiError, badRequest, forbidden } from '../common/http'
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
  /**
   * 多活跃户：active_household_id 为空且该用户活跃户 > 1 → 强制选一次。
   * 只提示、不拒绝：老客户端忽略此位，仍按 token.hh 正常工作。
   */
  needs_selection?: boolean
  /** 本次会话所属户名；切户响应必带，便于客户端立刻刷新标题 */
  household_name?: string
}

@Injectable()
export class AuthService {
  constructor(private readonly db: Db) {}

  async loginWithCode(code: string): Promise<SessionOut> {
    const openid = await this.openidOf(code)

    /*
     * ① 活跃成员行 —— `m.left_at IS NULL` 是硬要求，不是优化。
     * 少了这三个词，被移除者重新登录就回到原户（R-3，最高危的越权复活）。
     *
     * 多活跃户：优先取 users.active_household_id（切户后持久化的选择）；
     * 若它为空且活跃户 > 1，登录仍给一个可用的户，但回 needs_selection=true 强制选一次。
     * refresh 刻意不做这件事（见 refresh 注释），避免悄悄改掉另一台设备在途会话的户。
     */
    const active = await this.db.one<{
      user_id: string
      household_id: string
      role: string
      active_household_id: string | null
      active_count: number | string
    }>(
      `SELECT u.id AS user_id, m.household_id, m.role, u.active_household_id,
              (SELECT count(*) FROM members mm
                WHERE mm.user_id = u.id AND mm.left_at IS NULL) AS active_count
         FROM users u JOIN members m ON m.user_id = u.id
        WHERE u.openid = $1 AND m.left_at IS NULL
        ORDER BY (m.household_id = u.active_household_id) DESC, m.created_at ASC, m.id ASC LIMIT 1`,
      [openid]
    )
    if (active) {
      // active_household_id 为空且活跃户 > 1 → needs_selection=true，强制选一次。
      const needsSelection = Number(active.active_count) > 1 && !active.active_household_id
      return this.sessionOut(
        active.user_id,
        active.household_id,
        roleOf(active.role),
        needsSelection
      )
    }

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

  private sessionOut(
    userId: string,
    householdId: string,
    role: MemberRole | null,
    needsSelection = false,
    householdName?: string
  ): SessionOut {
    const tokens = signSession(userId, householdId)
    return {
      ...tokens,
      user_id: userId,
      household_id: householdId,
      member_active: role !== null,
      role,
      needs_selection: needsSelection,
      ...(householdName === undefined ? {} : { household_name: householdName })
    }
  }

  /**
   * 切换当前户：只改 users.active_household_id（用户级偏好）+ 重签会话，
   * 不动 members 任何行，也不搬任何数据。旧 token 仍指向旧户且继续有效 ——
   * 它对该户的成员关系没被删，MemberGuard 的 user_id + token.hh 双条件照常通过。
   */
  async switchHousehold(userId: string, targetHouseholdId: string): Promise<SessionOut> {
    const member = await this.db.one<{ role: string }>(
      `SELECT role FROM members
        WHERE user_id = $1 AND household_id = $2 AND left_at IS NULL`,
      [userId, targetHouseholdId]
    )
    if (!member) throw forbidden('NOT_A_MEMBER', '你不是该家庭的成员，不能切换')
    const house = await this.db.one<{ name: string }>(
      'SELECT name FROM households WHERE id = $1',
      [targetHouseholdId]
    )
    await this.db.query('UPDATE users SET active_household_id = $2 WHERE id = $1', [
      userId,
      targetHouseholdId
    ])
    return this.sessionOut(userId, targetHouseholdId, roleOf(member.role), false, house?.name)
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
  // 家庭名默认带 MMDD + 户号前 4 位：多户并存的手机上必须一眼能区分（与迁移 backfill 同格式）
  await q(
    `INSERT INTO households (id, name)
     VALUES ($1, '我的家·' || to_char(now(), 'MMDD') || '-' || left($2, 4))`,
    // 户号同时以 uuid($1) 与文本($2) 两种形态出现：pglite/postgres 对同一占位符
    // 做两种类型推导会报 "inconsistent types deduced for parameter"，必须拆成两个参数。
    [householdId, householdId]
  )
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
