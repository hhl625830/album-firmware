/**
 * member.types.ts — 成员体系对外形状（T24）
 *
 * 三条口径写死在这里，别再各写一份：
 *   1. 上限 8 人**含户主**（`MEMBER_LIMIT`，与 PRD §5.1 第 7 行一致）；
 *   2. 邀请码 6 位数字、24h、一次性（`INVITE_CODE_RE` / `INVITE_TTL_S`）；
 *   3. 响应里所有人数都带 `member_limit`：客户端要显示「n/8」，
 *      上限值只能由服务端给，客户端自己写死 8 就是第二份真相。
 */
import type { MemberRole } from '../household/household.types'
import { INVITE_TTL_S, MEMBER_LIMIT } from '../household/household.types'

export { INVITE_TTL_S, MEMBER_LIMIT }

/**
 * 6 位**纯数字**：邀请码要能被老人手输，也要能塞进二维码。
 * 从 100000 起，避免前导零在前端被吃掉时变成另一个码（000123 → 123 是另一个键）。
 */
export const INVITE_CODE_RE = /^[1-9]\d{5}$/

/** 邀请码长度（控制器侧 body 粗闸门用） */
export const INVITE_CODE_LEN = 6

/** 称呼上限：家里口语称呼 12 个汉字足够，与 display_name 列无长度约束解耦 */
export const DISPLAY_NAME_MAX = 12

/** 成员列表一项 */
export interface MemberView {
  user_id: string
  role: MemberRole
  display_name: string
  /** 是否就是发起本次请求的人 */
  is_self: boolean
  joined_at: string
}

/** `GET /v1/members` 响应：人数与上限成对出现，客户端不再自己算 8 */
export interface MemberListOut {
  members: MemberView[]
  member_count: number
  member_limit: number
}

/** `POST /v1/members/invites` 响应 */
export interface InviteOut {
  code: string
  expires_at: string
  expires_in: number
  /** 生成时的家庭人数，客户端可提示「已加入 n/8」 */
  member_count: number
  member_limit: number
}

/** `POST /v1/members/join` 响应：直接换发该家庭的会话令牌 */
export interface JoinOut {
  token: string
  refresh_token: string
  expires_in: number
  user_id: string
  household_id: string
  member_count: number
  member_limit: number
  /** true = 本来就是这个家的成员（幂等调用，未消耗邀请码） */
  already_member: boolean
}

/** `DELETE /v1/members/:userId` / `POST /v1/members/leave` 响应 */
export interface RemoveOut {
  user_id: string
  removed: true
}

/** `POST /v1/members/owner` 响应 */
export interface TransferOut {
  owner_user_id: string
  previous_owner_user_id: string
}

/** `POST /v1/members/dissolve` 响应：只给计数，不回传内容 */
export interface DissolveOut {
  dissolved: true
  members_left: number
  devices_unbound: number
  assets_deleted: number
}

/** 服务层需要的最小身份：`role` 由 MemberGuard 每请求查库得到，不从令牌来 */
export interface MemberActor {
  userId: string
  role: MemberRole
}

/* ------------------------------------------------------------------ T12 */
/* 最小成员加入只新增三个端点；成员治理（列表/移除/权限）仍沿用 V1.7 既有路由，
   T12 不新增任何治理入口。 */

/** `POST /v1/households/invites` —— 201 */
export interface InviteIssueOut {
  code: string
  expires_at: string
  role: 'member'
}

/** `POST /v1/households/invites/:code/accept` —— 200 */
export interface InviteAcceptOut {
  household_id: string
  /** 目标户名（迁移后家庭名可区分） */
  household_name: string
  /** 新加入恒为 'member'；幂等重放（含自己用自己码）返回库里的真实角色 */
  role: MemberRole
  /** false = 本来就在目标户（幂等重放/自己用自己码），不消耗邀请码 */
  joined: boolean
  tokens: { token: string; refresh_token: string; expires_in: number }
  /** true = 旧户成员身份原样保留（多活跃户语义），不退出、不搬数据 */
  previous_households_kept?: true
}

/** `GET /v1/households/mine` 的一项 */
export interface MyHouseholdView {
  household_id: string
  name: string
  role: MemberRole
  joined_at: string
  member_count: number
  device_count: number
  device_names: string[]
  /** 是否等于 users.active_household_id */
  is_current: boolean
}

/** `GET /v1/households/mine` 响应 */
export interface MyHouseholdsOut {
  households: MyHouseholdView[]
  active_household_id: string | null
  /** active 为空且活跃户 > 1 → 强制选一次 */
  needs_selection: boolean
}

/** `POST /v1/claim/resolve` —— 200，前端 bind 页按 kind 分流，绝不猜码类型 */
export interface ClaimResolveOut {
  kind: 'device' | 'member' | 'none'
}
