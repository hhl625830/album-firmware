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
  INVITE_TTL_S,
  InviteOut,
  JoinOut,
  MemberActor,
  MemberListOut,
  MemberView,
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

      /* 锁住 user 行：同一个人并发用两个不同码加入时，第二个会等第一个提交后再判 R5 */
      const user = (await q<{ id: string }>('SELECT id FROM users WHERE id = $1 FOR UPDATE', [userId]))[0]
      if (!user) throw unauthorized('USER_NOT_FOUND', '账号不存在，请重新登录')

      /*
       * R5 的**服务层**判定：一个微信号同时只能在一个家庭里。
       * 必须先给中文 400 —— 只靠 `members_one_active_household_idx` 兜底的话，
       * 用户看到的是一条唯一约束 500，而 PRD §5.1 第 6 行要的是「给出中文原因」。
       */
      const active = (
        await q<{ household_id: string }>(
          'SELECT household_id FROM members WHERE user_id = $1 AND left_at IS NULL LIMIT 1',
          [userId]
        )
      )[0]

      if (active) {
        if (active.household_id !== householdId) {
          throw badRequest(
            'MEMBER_IN_OTHER_HOUSEHOLD',
            '这个微信号已经加入其他家庭。请先在原家庭退出（户主请先转移户主或解散家庭），再加入新家庭'
          )
        }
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
   * 户主移除成员。**只动 `members` 一行**：
   * 照片（assets）与该成员的 pending 命令一律不动 —— 照片属户不属人（§1.1），
   * 而"照片仍在屏上、后续仍显示"是 PRD §5.1 第 4 行的原文要求。
   *
   * 即时失效不靠这里：`left_at` 一写，被移除者的下一个请求就被 `MemberGuard` 挡住。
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
      return { user_id: targetUserId, removed: true as const }
    })
  }

  /**
   * 本人退出家庭。
   *
   * 户主不能直接退出（R7）：否则立刻出现无主 household，而"一户恰一 owner"是唯一索引
   * 钉死的硬约束。户主只有两条路 —— 转移，或解散。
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
   * 解散家庭（仅户主）。一个事务内四件事，顺序即语义：
   *   ① 户软删（`dissolved_at`）  ② 成员全部 left_at  ③ 设备全部 unbound
   *   ④ 照片全部 deleted_at（进保留期），顺带作废 pending 命令与在途邀请码。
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

      const members = await q<{ id: string }>(
        `UPDATE members SET left_at = now(), updated_at = now()
          WHERE household_id = $1 AND left_at IS NULL RETURNING id`,
        [householdId]
      )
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
