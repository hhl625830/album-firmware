/**
 * member.service.ts — 家庭成员体系（T24）
 *
 * 授权模型（规则 R1/R2，写死不改）：
 *   - **读/写照片的授权判据只有 `members` 的活跃行**（`left_at IS NULL`）。
 *     `MemberGuard` 每请求查一次活跃行，被移除者的下一个请求就 401 `MEMBER_REVOKED`。
 *   - `role` 只判「能否邀请 / 移除 / 转移 / 解散」，**不判能否看照片**。
 *     所以这里只有两种身份（owner / member），没有内容分级。
 *
 * 三件必须由数据库而不是代码来保证的事（都有唯一索引兜底）：
 *   - R4 一户恰一 active owner → `members_one_owner_idx`
 *   - R5 一微信号恰一 active household → `members_one_active_household_idx`
 *   - R6 上限 8 人含户主 → 本文件用 `SELECT ... FOR UPDATE` 锁 household 行串行化计数
 *     （索引管不了"数不超过 8"，只能靠行锁，否则并发加入会超卖）
 *
 * 邀请码为什么单独一张表：`claim_codes` 的消费主体是**设备 SN**（`claimed_sn`），
 * 拿它承载「码 → 人」等于开一条"用家庭成员码抢设备"的串户入口。
 */
import { Injectable, Logger } from '@nestjs/common'
import { randomInt, randomUUID } from 'node:crypto'
import type { QueryFn } from '../common/db'
import { Db } from '../common/db'
import { ApiError, badRequest, conflict, forbidden, notFound, tooMany, unauthorized } from '../common/http'
import { FixedWindowLimiter } from '../common/rate-limit'
import { signSession } from '../common/tokens'
import { MEMBER_LIMIT } from '../household/household.types'
import {
  DISPLAY_NAME_MAX,
  DissolveOut,
  INVITE_CODE_RE,
  INVITE_TTL_S,
  InviteAcceptOut,
  InviteIssueOut,
  InviteOut,
  JoinOut,
  MemberActor,
  MemberListOut,
  MemberView,
  MyHouseholdsOut,
  MyHouseholdView,
  RemoveOut,
  TransferOut
} from './member.types'

/**
 * 邀请码猜解的入口闸门。
 *
 * 为什么必须有：邀请码 6 位数字（1e6 空间）而加入成功 = **看到这家全部照片**。
 * 这不是「泄露一点信息」，比设备配对码更严重。所以按 IP + 全局两道固定窗口限流，
 * 只有「码不对 / 已用 / 过期」三种结果计入猜错，服务端故障与成功都退还额度 ——
 * 与 device/claim-throttle.ts 同一套纪律（同一个仓库只该有一种限流语义）。
 */
const INVITE_WINDOW_S = Number(process.env.INVITE_WINDOW_S || 300)
const INVITE_MAX_FAILS = Number(process.env.INVITE_MAX_FAILS || 8)
const INVITE_GLOBAL_WINDOW_S = Number(process.env.INVITE_GLOBAL_WINDOW_S || 600)
const INVITE_GLOBAL_FAILS = Number(process.env.INVITE_GLOBAL_FAILS || 60)

/** T12 签发闸门：同一 owner 60s 最多 5 张（防刷码/猜码），与加入侧猜错限流彼此独立 */
const ISSUE_WINDOW_MS = 60 * 1000
const ISSUE_MAX = 5

/** 只有这三种失败算「猜错」；其它错误（数据库故障等）不记在用户头上 */
function isInviteGuessFailure(e: unknown): boolean {
  if (!(e instanceof ApiError)) return false
  return (
    e.code === 'INVITE_CODE_INVALID' || e.code === 'INVITE_CODE_USED' || e.code === 'INVITE_CODE_EXPIRED'
  )
}

class InviteThrottle {
  private readonly perIp = new FixedWindowLimiter(INVITE_MAX_FAILS, INVITE_WINDOW_S * 1000)
  private readonly global = new FixedWindowLimiter(INVITE_GLOBAL_FAILS, INVITE_GLOBAL_WINDOW_S * 1000)
  private readonly logger = new Logger('member.invite')

  begin(ip: string): void {
    const g = this.global.take('*')
    if (!g.allowed) {
      this.warnLimited('global', ip, g.retryAfterS, this.global.peek('*'), INVITE_GLOBAL_WINDOW_S)
      throw tooMany('JOIN_RATE_LIMITED', '加入请求过于频繁，请稍后再试', g.retryAfterS)
    }
    const s = this.perIp.take(ip)
    if (!s.allowed) {
      this.global.refund('*')
      this.warnLimited('per_ip', ip, s.retryAfterS, this.perIp.peek(ip), INVITE_WINDOW_S)
      throw tooMany('JOIN_RATE_LIMITED', `邀请码错误次数过多，请 ${s.retryAfterS} 秒后再试`, s.retryAfterS)
    }
  }

  /**
   * 限流命中必须留下一条**专属 WARN**，不能只靠 http.access 的 429 行。
   *
   * 为什么非要有：访问日志只是一行状态码，运维看到 429 时回答不了三个问题 ——
   * 是被单 IP 还是全局挡的、还有几秒解封、这个人窗口内已经错了几次。
   * 而"邀请码被猜"是**安全事件**，安全事件不能只以 INFO 级别出现在访问日志里。
   * 字段固定，便于日志检索与告警规则直接按 `invite_join_rate_limited` 抓。
   */
  private warnLimited(
    reason: 'global' | 'per_ip',
    ip: string,
    retryAfterS: number,
    fails: { count: number; limit: number; resetInS: number },
    windowS: number
  ): void {
    this.logger.warn(
      `invite_join_rate_limited ip=${ip || 'unknown'} reason=${reason} retry_after_s=${retryAfterS} ` +
        `fails_in_window=${fails.count} fails_limit=${fails.limit} window_s=${windowS} reset_in_s=${fails.resetInS}`
    )
  }

  /** guilty=true：这次是一次猜错，额度就此消耗；false：把占位退掉 */
  settle(ip: string, guilty: boolean): void {
    if (guilty) return
    this.perIp.refund(ip)
    this.global.refund('*')
  }

  reset(): void {
    this.perIp.reset()
    this.global.reset()
  }
}

@Injectable()
export class MemberService {
  private readonly throttle = new InviteThrottle()
  /** T12 按 owner 分桶；6 位码空间只有 1e6，签发额度必须独立于猜错额度 */
  private readonly issueLimiter = new FixedWindowLimiter(ISSUE_MAX, ISSUE_WINDOW_MS)

  constructor(private readonly db: Db) {}

  /* ------------------------------------------------------------------ 读 */

  /**
   * 成员列表（PRD §5.1 第 3 行「n/8 与谁传的」的人数那一半）。
   *
   * 户主排最前：客户端第一屏要能直接告诉用户"谁是户主"，而不是让用户点进去看角色。
   * `is_self` 让客户端渲染「我」，避免拿 user_id 去比对（比对逻辑一旦分叉，
   * 就会出现"把自己渲染成别人"这种最伤信任的 bug）。
   */
  async list(householdId: string, selfUserId: string): Promise<MemberListOut> {
    const rows = await this.db.query<{
      user_id: string
      role: string
      display_name: string
      created_at: Date
    }>(
      `SELECT user_id, role, display_name, created_at
         FROM members
        WHERE household_id = $1 AND left_at IS NULL
        ORDER BY (role = 'owner') DESC, created_at ASC, id ASC`,
      [householdId]
    )

    const members: MemberView[] = rows.map((r) => ({
      user_id: r.user_id,
      role: r.role === 'owner' ? 'owner' : 'member',
      display_name: r.display_name || '',
      is_self: r.user_id === selfUserId,
      joined_at: new Date(r.created_at).toISOString()
    }))

    return { members, member_count: members.length, member_limit: MEMBER_LIMIT }
  }

  /* ---------------------------------------------------------------- 邀请 */

  /**
   * 生成邀请码（仅户主）。6 位数字、24h、一次性。
   *
   * 容量检查与建码在**同一个事务**里，并且先 `FOR UPDATE` 锁 household 行：
   * 两个人同时点邀请时，后一个会看到前者已经建好的状态，不会双双通过检查。
   * 已有未使用的旧码**不主动作废** —— 一户同时邀请两位老人是正常场景；
   * 猜解面靠上面的限流与 24h TTL 控制，而不是靠"同时只许有一个码"。
   */
  async invite(householdId: string, actor: MemberActor): Promise<InviteOut> {
    this.assertOwner(actor, '邀请成员')

    return this.db.tx(async (q) => {
      const count = await this.lockHouseholdAndCount(q, householdId)
      if (count >= MEMBER_LIMIT) {
        throw badRequest(
          'MEMBER_LIMIT_REACHED',
          `家庭成员已达 ${MEMBER_LIMIT} 人上限（含户主），请先移除成员再邀请`
        )
      }

      const code = await this.newInviteCode(q, householdId, actor.userId)
      const row = (
        await q<{ expires_at: Date }>('SELECT expires_at FROM member_invites WHERE code = $1', [code])
      )[0]

      return {
        code,
        expires_at: new Date(row.expires_at).toISOString(),
        expires_in: INVITE_TTL_S,
        member_count: count,
        member_limit: MEMBER_LIMIT
      }
    })
  }

  /* ---------------------------------------------------------------- 加入 */

  /**
   * 凭邀请码加入家庭，并**当场换发该家庭的会话令牌**。
   *
   * 身份来自会话令牌（谁在扫这个码），归属来自邀请码（加到哪个家）。
   * 两者都不是客户端可自由填写的字段 —— 这是本接口不被当成"跨户通道"的前提。
   */
  async join(userId: string, code: string, displayName: string | null, ip = ''): Promise<JoinOut> {
    this.throttle.begin(ip)
    try {
      const out = await this.joinOnce(userId, code, displayName)
      this.throttle.settle(ip, false)
      return out
    } catch (e) {
      this.throttle.settle(ip, isInviteGuessFailure(e))
      throw e
    }
  }

  private async joinOnce(userId: string, code: string, displayName: string | null): Promise<JoinOut> {
    return this.db.tx(async (q) => {
      const invite = (
        await q<{ household_id: string; expires_at: Date; used_at: Date | null }>(
          'SELECT household_id, expires_at, used_at FROM member_invites WHERE code = $1 FOR UPDATE',
          [code]
        )
      )[0]
      if (!invite) throw badRequest('INVITE_CODE_INVALID', '邀请码不正确，请让户主重新生成')
      if (invite.used_at) throw badRequest('INVITE_CODE_USED', '该邀请码已被使用，请让户主重新生成')
      if (new Date(invite.expires_at).getTime() <= Date.now()) {
        throw badRequest('INVITE_CODE_EXPIRED', '邀请码已超过 24 小时，请让户主重新生成')
      }

      const householdId = invite.household_id

      /* 锁住 user 行：同一个人并发用两个不同码加入时，第二个会等第一个提交后再判容量 */
      const user = (await q<{ id: string }>('SELECT id FROM users WHERE id = $1 FOR UPDATE', [userId]))[0]
      if (!user) throw unauthorized('USER_NOT_FOUND', '账号不存在，请重新登录')

      /*
       * 多活跃户语义（R5 已由产品决策放开）：一个人可同时属于多个 household。
       * 活跃行必须**按目标户查**——不加上 household_id 时，多个活跃户会随机取到其中一户，
       * 幂等判定与"是否新增"就全乱了。旧户身份不退出、不搬数据。
       */
      const active = (
        await q<{ household_id: string }>(
          `SELECT household_id FROM members
            WHERE user_id = $1 AND household_id = $2 AND left_at IS NULL LIMIT 1`,
          [userId, householdId]
        )
      )[0]

      if (active) {
        // 幂等：本来就是这个家的成员 → 换发令牌，但不消耗邀请码（重扫同一个码不该报错）
        const count = await this.activeCount(q, householdId)
        const tokens = signSession(userId, householdId)
        return {
          ...tokens,
          user_id: userId,
          household_id: householdId,
          member_count: count,
          member_limit: MEMBER_LIMIT,
          already_member: true
        }
      }

      const count = await this.lockHouseholdAndCount(q, householdId)
      if (count >= MEMBER_LIMIT) {
        throw badRequest('MEMBER_LIMIT_REACHED', `家庭成员已达 ${MEMBER_LIMIT} 人上限（含户主）`)
      }

      /*
       * 软删可复活的唯一写法：同户再入复用**同一行**（`ON CONFLICT (household_id,user_id)`），
       * 只把 `left_at` 抹平、role 归 member。
       * 为什么不删行重建：删行会丢掉 display_name，而「谁传的」在成员退出后还要能读（§1.1）。
       * 为什么 role 必须显式写 'member'：留给他默认值等于让"再入者"继承上次的身份。
       */
      const name = normalizeDisplayName(displayName)
      await q(
        `INSERT INTO members (id, household_id, user_id, role, display_name, updated_at)
         VALUES ($1, $2, $3, 'member', $4, now())
         ON CONFLICT (household_id, user_id) DO UPDATE
           SET left_at = NULL,
               role = 'member',
               display_name = EXCLUDED.display_name,
               removed_by_user_id = NULL,
               updated_at = now()`,
        [randomUUID(), householdId, userId, name]
      )

      await q('UPDATE member_invites SET used_at = now(), used_by_user_id = $2 WHERE code = $1', [
        code,
        userId
      ])

      const tokens = signSession(userId, householdId)
      return {
        ...tokens,
        user_id: userId,
        household_id: householdId,
        member_count: count + 1,
        member_limit: MEMBER_LIMIT,
        already_member: false
      }
    })
  }

  /* ---------------------------------------------------------------- 移除 */

  /**
   * 户主移除成员。只动 `members` 一行，外加清掉被移除者仍指向本户的当前户指针：
   * 照片（assets）与该成员的 pending 命令一律不动 —— 照片属户不属人（§1.1），
   * 而"照片仍在屏上、后续仍显示"是 PRD §5.1 第 4 行的原文要求。
   *
   * 即时失效不靠这里：`left_at` 一写，被移除者的下一个请求就被 `MemberGuard` 挡住。
   * `users.active_household_id` 只在仍指向本户时清空；多活跃户下用户后来显式选的其它户
   * 不能被这次移除抹掉（`GET /v1/households/mine` 直接读这个指针回显）。
   */
  async remove(householdId: string, actor: MemberActor, targetUserId: string): Promise<RemoveOut> {
    this.assertOwner(actor, '移除成员')
    if (actor.userId === targetUserId) {
      throw badRequest('CANNOT_REMOVE_SELF', '户主不能移除自己；请先转移户主，或解散家庭')
    }

    return this.db.tx(async (q) => {
      const target = (
        await q<{ id: string; role: string }>(
          `SELECT id, role FROM members
            WHERE household_id = $1 AND user_id = $2 AND left_at IS NULL FOR UPDATE`,
          [householdId, targetUserId]
        )
      )[0]
      if (!target) throw notFound('MEMBER_NOT_FOUND', '该成员已不在本家庭')
      if (target.role === 'owner') {
        throw badRequest('CANNOT_REMOVE_OWNER', '不能移除户主；请先转移户主')
      }

      await q(
        `UPDATE members SET left_at = now(), removed_by_user_id = $3, updated_at = now()
          WHERE id = $1 AND household_id = $2`,
        [target.id, householdId, actor.userId]
      )
      // 被移除者若正把本户当"当前户"，清掉这个选择记录，避免 mine / 登录回显 stale 指针。
      await q(
        `UPDATE users SET active_household_id = NULL
          WHERE id = $1 AND active_household_id = $2`,
        [targetUserId, householdId]
      )
      return { user_id: targetUserId, removed: true as const }
    })
  }

  /**
   * 本人退出家庭。
   *
   * 户主不能直接退出（R7）：否则立刻出现无主 household，而"一户恰一 owner"是唯一索引
   * 钉死的硬约束。户主只有两条路 —— 转移，或解散。
   *
   * 退出时与移除一样清掉仍指向本户的当前户指针，只改自己、不碰其它户的选择记录。
   */
  async leave(householdId: string, userId: string): Promise<RemoveOut> {
    return this.db.tx(async (q) => {
      const row = (
        await q<{ id: string; role: string }>(
          `SELECT id, role FROM members
            WHERE household_id = $1 AND user_id = $2 AND left_at IS NULL FOR UPDATE`,
          [householdId, userId]
        )
      )[0]
      if (!row) throw unauthorized('MEMBER_REVOKED', '你已不在该家庭')
      if (row.role === 'owner') {
        throw conflict('OWNER_CANNOT_LEAVE', '户主不能直接退出；请先转移户主，或解散家庭')
      }

      await q('UPDATE members SET left_at = now(), updated_at = now() WHERE id = $1', [row.id])
      await q(
        `UPDATE users SET active_household_id = NULL
          WHERE id = $1 AND active_household_id = $2`,
        [userId, householdId]
      )
      return { user_id: userId, removed: true as const }
    })
  }

  /* ------------------------------------------------------------ 户主转移 */

  /**
   * 户主转移：单事务内「先降旧户主、再升新户主」。
   *
   * 顺序不能反：反序会在中间态出现两个 active owner，直接撞 `members_one_owner_idx`。
   */
  async transferOwner(
    householdId: string,
    actor: MemberActor,
    targetUserId: string
  ): Promise<TransferOut> {
    this.assertOwner(actor, '转移户主')
    if (actor.userId === targetUserId) throw badRequest('ALREADY_OWNER', '你已经是户主')

    return this.db.tx(async (q) => {
      const target = (
        await q<{ id: string; role: string }>(
          `SELECT id, role FROM members
            WHERE household_id = $1 AND user_id = $2 AND left_at IS NULL FOR UPDATE`,
          [householdId, targetUserId]
        )
      )[0]
      if (!target) throw conflict('MEMBER_GONE', '要转移给的成员已不在本家庭，请刷新后重试')
      if (target.role === 'owner') throw badRequest('ALREADY_OWNER', '该成员已经是户主')

      const demoted = await q<{ id: string }>(
        `UPDATE members SET role = 'member', updated_at = now()
          WHERE household_id = $1 AND user_id = $2 AND role = 'owner' AND left_at IS NULL
          RETURNING id`,
        [householdId, actor.userId]
      )
      if (!demoted.length) throw conflict('NOT_OWNER_ANYMORE', '你已不是户主，请刷新后重试')

      await q(`UPDATE members SET role = 'owner', updated_at = now() WHERE id = $1`, [target.id])
      return { owner_user_id: targetUserId, previous_owner_user_id: actor.userId }
    })
  }

  /* ---------------------------------------------------------------- 解散 */

  /**
   * 解散家庭（仅户主）。一个事务内五件事，顺序即语义：
   *   ① 户软删（`dissolved_at`）  ② 成员全部 left_at + 清掉仍指向本户的当前户指针
   *   ③ 设备全部 unbound  ④ 照片全部 deleted_at（进保留期）
   *   ⑤ 顺带作废 pending 命令与在途邀请码。
   *
   * 为什么必须先写 `dissolved_at`：它是幂等闸门。重复点解散时 ① 命中 0 行就整体回滚，
   * 不会把"已解散"的家庭再清一遍（也不会把 ③④ 的计数刷成 0 骗人）。
   */
  async dissolve(householdId: string, actor: MemberActor): Promise<DissolveOut> {
    this.assertOwner(actor, '解散家庭')

    return this.db.tx(async (q) => {
      const house = (
        await q<{ id: string }>(
          `UPDATE households SET dissolved_at = now()
            WHERE id = $1 AND dissolved_at IS NULL RETURNING id`,
          [householdId]
        )
      )[0]
      if (!house) throw conflict('HOUSEHOLD_DISSOLVED', '该家庭已解散')

      const members = await q<{ id: string; user_id: string }>(
        `UPDATE members SET left_at = now(), updated_at = now()
          WHERE household_id = $1 AND left_at IS NULL RETURNING id, user_id`,
        [householdId]
      )
      // 被解散户的成员若正把本户当"当前户"，一并清掉选择记录；
      // 只清本次 left 的用户且只清仍指向本户的指针，不误伤其后来显式选的其它户。
      // house 的 dissolved_at 幂等闸门保证重复解散整体回滚，这里不会重复执行。
      if (members.length > 0) {
        await q(
          `UPDATE users SET active_household_id = NULL
            WHERE active_household_id = $1 AND id = ANY($2::uuid[])`,
          [householdId, members.map((m) => m.user_id)]
        )
      }
      const devices = await q<{ id: string }>(
        `UPDATE devices SET unbound_at = now(), secret_hash = NULL
          WHERE household_id = $1 AND unbound_at IS NULL RETURNING id`,
        [householdId]
      )
      const assets = await q<{ id: string }>(
        `UPDATE assets SET deleted_at = now()
          WHERE household_id = $1 AND deleted_at IS NULL RETURNING id`,
        [householdId]
      )

      await q(
        `UPDATE pending_commands SET expires_at = now()
          WHERE household_id = $1 AND acked_at IS NULL AND expires_at > now()`,
        [householdId]
      )
      await q(
        `UPDATE member_invites SET expires_at = now()
          WHERE household_id = $1 AND used_at IS NULL AND expires_at > now()`,
        [householdId]
      )

      // 对象存储里的字节交给 maintenance/storage-gc.service.ts 回收（软删即入口消失）
      return {
        dissolved: true as const,
        members_left: members.length,
        devices_unbound: devices.length,
        assets_deleted: assets.length
      }
    })
  }

  /* ------------------------------------------------------------------ T12 */
  /* 以下三个方法是 V1.8 T12 的最小成员加入。刻意与 V1.7 的 list/remove/owner/dissolve
     分开：T12 只加"签发 + 接受 + 码仲裁"，不新增任何成员治理入口。 */

  /**
   * T12 签发：仅 owner，60s 内最多 5 张。
   *
   * 幂等由全局 `IdempotencyInterceptor` 保证（按 household_id + key 存首次 body），
   * 所以同一个 key 重放拿到的就是第一次的 code，不会生成第二张码。
   * 这里只做"签发动作"本身，不碰 V1.7 的 invite()（那是另一条路由、另一种响应形状）。
   */
  async issueInvite(householdId: string, actor: MemberActor): Promise<InviteIssueOut> {
    if (actor.role !== 'owner') throw forbidden('NOT_OWNER', '只有户主可以签发邀请码')
    const gate = this.issueLimiter.take(actor.userId)
    if (!gate.allowed) throw tooMany('RATE_LIMITED', '签发邀请过于频繁，请稍后再试', gate.retryAfterS)
    try {
      return await this.db.tx(async (q) => {
        // 二次确认 owner：MemberGuard 已查过，这里防"签发瞬间被降权"的并发窗口
        const owner = (
          await q<{ user_id: string }>(
            `SELECT user_id FROM members
              WHERE household_id = $1 AND user_id = $2 AND role = 'owner' AND left_at IS NULL`,
            [householdId, actor.userId]
          )
        )[0]
        if (!owner) throw forbidden('NOT_OWNER', '只有户主可以签发邀请码')

        let code = ''
        for (let attempt = 0; attempt < 5; attempt++) {
          const candidate = String(randomInt(100_000, 1_000_000))
          const row = (
            await q<{ code: string }>(
              `INSERT INTO member_invites (code, household_id, role, invited_by, expires_at)
               VALUES ($1, $2, 'member', $3, now() + ($4 || ' seconds')::interval)
               ON CONFLICT (code) DO NOTHING
               RETURNING code`,
              [candidate, householdId, actor.userId, String(INVITE_TTL_S)]
            )
          )[0]
          if (row) {
            code = row.code
            break
          }
        }
        if (!code) throw conflict('INVITE_CODE_EXHAUSTED', '邀请码生成失败，请重试')
        const exp = (
          await q<{ expires_at: Date }>('SELECT expires_at FROM member_invites WHERE code = $1', [code])
        )[0]
        return { code, expires_at: new Date(exp.expires_at).toISOString(), role: 'member' as const }
      })
    } catch (err) {
      // 签发失败不该吃掉额度（服务端故障不能记在用户头上）
      this.issueLimiter.refund(actor.userId)
      throw err
    }
  }

  /**
   * 接受邀请：消费主体只来自会话 `user_id`，目标户号**只从码查**，不信客户端。
   *
   * 多活跃户语义（产品定稿）：加入新家 = **只新增一条目标户成员行**。
   * 旧户成员身份原样保留（owner / 设备 / 资产 / 命令 / place epoch 一概不动），
   * 不退出、不搬数据；旧 token 对旧户继续有效（MemberGuard 按 user_id + token.hh 双条件查）。
   *
   * 校验三条：①码存在/未用/未过期 ②目标户存在 ③目标户已有活跃行→幂等 joined:false。
   * 活跃行查询**必须带 household_id**：多身份下不带会随机取到别的户。
   *
   * 必须重签会话：新 token 的 hh 指向目标户，否则客户端进的还是旧家。
   */
  async acceptInvite(userId: string, code: string): Promise<InviteAcceptOut> {
    if (!INVITE_CODE_RE.test(code)) throw badRequest('INVALID_ARGUMENT', '邀请码是 6 位数字')

    return this.db.tx(async (q) => {
      // ① 锁住码行：两人同时消费同一码时，后者看到 used_at 而非双入
      const invite = (
        await q<{ household_id: string; expires_at: Date; used_at: Date | null }>(
          'SELECT household_id, expires_at, used_at FROM member_invites WHERE code = $1 FOR UPDATE',
          [code]
        )
      )[0]
      if (!invite) throw notFound('INVITE_NOT_FOUND', '邀请码不存在')

      // ② 目标户必须存在（未被物理清理）
      const target = (
        await q<{ id: string; name: string }>(
          'SELECT id, name FROM households WHERE id = $1',
          [invite.household_id]
        )
      )[0]
      if (!target) throw notFound('INVITE_NOT_FOUND', '邀请码对应的家庭不存在')

      /*
       * ③ 查**目标户**的活跃成员行（必须带 household_id，多身份下不可省略）。
       * 已在目标户 → 幂等成功，先于 used_at / 过期判定：
       * 第一次 accept 成功后码已 used，若先判 used，弱网重复点击会拿 409。
       * SELF_INVITE 也落这里，不单独报错。旧户身份一律不查、不动。
       */
      const active = (
        await q<{ role: string }>(
          `SELECT role FROM members
            WHERE user_id = $1 AND household_id = $2 AND left_at IS NULL FOR UPDATE`,
          [userId, invite.household_id]
        )
      )[0]

      if (active) {
        const tokens = signSession(userId, invite.household_id)
        return {
          household_id: invite.household_id,
          household_name: target.name,
          role: active.role === 'owner' ? 'owner' : 'member',
          joined: false,
          tokens,
          previous_households_kept: true
        }
      }

      // ① 其余情况才校验码状态：用过 → 409，过期 → 410
      if (invite.used_at) throw conflict('INVITE_USED', '邀请码已被使用')
      if (new Date(invite.expires_at).getTime() <= Date.now()) {
        throw new ApiError(410, 'INVITE_EXPIRED', '邀请码已过期')
      }

      await q(
        `INSERT INTO members (id, household_id, user_id, role, display_name, updated_at)
         VALUES ($1, $2, $3, 'member', $4, now())
         ON CONFLICT (household_id, user_id) DO UPDATE
           SET left_at = NULL, role = 'member', updated_at = now()`,
        [randomUUID(), invite.household_id, userId, '家人']
      )
      await q('UPDATE member_invites SET used_at = now(), used_by_user_id = $2 WHERE code = $1', [
        code,
        userId
      ])

      const tokens = signSession(userId, invite.household_id)
      return {
        household_id: invite.household_id,
        household_name: target.name,
        role: 'member' as const,
        joined: true,
        tokens,
        previous_households_kept: true
      }
    })
  }

  /**
   * `GET /v1/households/mine`：列出我的所有活跃户。
   * 只读成员表，绝不按 token.hh 过滤（那正好会把"其它家"藏掉）——
   * 身份由 user_id 界定，数据仍只在各户自己的接口里按 token.hh 取，0 串户。
   */
  async myHouseholds(userId: string): Promise<MyHouseholdsOut> {
    const user = await this.db.one<{ active_household_id: string | null }>(
      'SELECT active_household_id FROM users WHERE id = $1',
      [userId]
    )
    if (!user) throw unauthorized('USER_NOT_FOUND', '账号不存在，请重新登录')

    const rows = await this.db.query<{
      household_id: string
      name: string
      role: string
      joined_at: Date
      member_count: number | string
      device_count: number | string
      device_names: string[] | null
    }>(
      `SELECT m.household_id, h.name, m.role, m.created_at AS joined_at,
              (SELECT count(*) FROM members mm
                WHERE mm.household_id = m.household_id AND mm.left_at IS NULL) AS member_count,
              (SELECT count(*) FROM devices d
                WHERE d.household_id = m.household_id AND d.unbound_at IS NULL) AS device_count,
              (SELECT COALESCE(array_agg(d.name ORDER BY d.name), '{}')
                 FROM devices d
                WHERE d.household_id = m.household_id AND d.unbound_at IS NULL) AS device_names
         FROM members m JOIN households h ON h.id = m.household_id
        WHERE m.user_id = $1 AND m.left_at IS NULL
        ORDER BY (m.household_id = $2) DESC, m.created_at ASC, m.id ASC`,
      [userId, user.active_household_id]
    )

    const households: MyHouseholdView[] = rows.map((r) => ({
      household_id: r.household_id,
      name: r.name,
      role: r.role === 'owner' ? 'owner' : 'member',
      joined_at: new Date(r.joined_at).toISOString(),
      member_count: Number(r.member_count),
      device_count: Number(r.device_count),
      device_names: r.device_names || [],
      is_current: r.household_id === user.active_household_id
    }))
    return {
      households,
      active_household_id: user.active_household_id,
      needs_selection: households.length > 1 && !user.active_household_id
    }
  }

  /** `PUT /v1/households/me/name`：仅 owner 改当前户名；名字只属于户，不影响任何资产 */
  async renameHousehold(householdId: string, actor: MemberActor, name: string) {
    if (actor.role !== 'owner') throw forbidden('NOT_OWNER', '只有户主可以修改家庭名')
    const row = await this.db.one<{ name: string }>(
      'UPDATE households SET name = $2 WHERE id = $1 RETURNING name',
      [householdId, name]
    )
    if (!row) throw notFound('HOUSEHOLD_NOT_FOUND', '家庭不存在')
    return { household_id: householdId, name: row.name }
  }

  /**
   * T12 码仲裁：先查设备码再查成员码，都不中返回 none。
   * 前端 bind 页一个输入框走到底，由服务端裁决 kind —— 客户端猜码类型等于给串户留缝。
   */
  async resolveCode(code: string): Promise<'device' | 'member' | 'none'> {
    /*
     * 这里是**码仲裁**，不是成员码校验：设备 claim 码由 `randomInt(0,1e6).padStart(6,'0')`
     * 生成，**允许前导零**；若套用成员码的 `[1-9]\d{5}` 会把约 1/10 的设备码误判成 none。
     */
    if (!/^\d{6}$/.test(code)) return 'none'
    const device = await this.db.one<{ code: string }>(
      'SELECT code FROM claim_codes WHERE code = $1 AND used_at IS NULL AND expires_at > now()',
      [code]
    )
    if (device) return 'device'
    const member = await this.db.one<{ code: string }>(
      'SELECT code FROM member_invites WHERE code = $1 AND used_at IS NULL AND expires_at > now()',
      [code]
    )
    return member ? 'member' : 'none'
  }

  /* --------------------------------------------------------------- 内部 */

  private assertOwner(actor: MemberActor, action: string): void {
    if (actor.role !== 'owner') throw forbidden('OWNER_ONLY', `只有户主可以${action}`)
  }

  /**
   * 锁 household 行 + 数活跃成员。**行锁是 R6（≤8 人）的唯一执行点**：
   * 唯一索引管不了"数量上限"，并发加入只能靠串行化。
   */
  private async lockHouseholdAndCount(q: QueryFn, householdId: string): Promise<number> {
    const house = (
      await q<{ id: string; dissolved_at: Date | null }>(
        'SELECT id, dissolved_at FROM households WHERE id = $1 FOR UPDATE',
        [householdId]
      )
    )[0]
    if (!house) throw notFound('HOUSEHOLD_NOT_FOUND', '家庭不存在')
    if (house.dissolved_at) throw conflict('HOUSEHOLD_DISSOLVED', '该家庭已解散')
    return this.activeCount(q, householdId)
  }

  private async activeCount(q: QueryFn, householdId: string): Promise<number> {
    const rows = await q<{ n: string }>(
      'SELECT count(*) AS n FROM members WHERE household_id = $1 AND left_at IS NULL',
      [householdId]
    )
    return Number(rows[0]?.n || 0)
  }

  /**
   * 分配 6 位码。重复键靠 `ON CONFLICT DO NOTHING` 重试，不先查后插 ——
   * 先查后插在并发下仍会撞键，而撞键时的 500 会被误读成"服务坏了"。
   */
  private async newInviteCode(q: QueryFn, householdId: string, createdBy: string): Promise<string> {
    for (let attempt = 0; attempt < 5; attempt++) {
      const code = String(randomInt(100_000, 1_000_000))
      const row = (
        await q<{ code: string }>(
          `INSERT INTO member_invites (code, household_id, created_by_user_id, expires_at)
           VALUES ($1, $2, $3, now() + ($4 || ' seconds')::interval)
           ON CONFLICT (code) DO NOTHING
           RETURNING code`,
          [code, householdId, createdBy, String(INVITE_TTL_S)]
        )
      )[0]
      if (row) return row.code
    }
    throw conflict('INVITE_CODE_EXHAUSTED', '邀请码生成失败，请重试')
  }
}

/** 称呼归一：空白 → 「家人」；超长按码点截断（emoji 不被切成半个） */
function normalizeDisplayName(raw: string | null): string {
  const s = (raw || '').trim()
  if (!s) return '家人'
  return Array.from(s).slice(0, DISPLAY_NAME_MAX).join('')
}
