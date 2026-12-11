/**
 * household.types.ts — 家庭摘要的集中类型（T23）
 *
 * 为什么单独成文件：`/v1/households/me` 是 2/6/14/30s 的显示轮询链路，
 * 它的响应形状是**双端契约**（小程序四态判定直接读 `now_showing` + `last_command`）。
 * 类型散在 service 里时，任何人改字段都不会有人发现客户端要跟着改；
 * 集中在这里，改字段必然 diff 到这一个文件。
 *
 * 约定（写死不商量）：
 *   `now_showing` 答"屏上亮着哪张"（只认已成功展示的命令）；
 *   `last_command` 答"我那条命令结束了没有"（ack 与否都算，含 failed / ignored / 过期）。
 *   两者**绝不合并**成一个字段 —— 一个字段无法同时表达这两件事，
 *   合并后必然有一半语义在说谎。
 */

/** 成员身份：只判「能否邀请/移除/转移/解散」，**不判能否看照片**（规则 R2） */
export type MemberRole = 'owner' | 'member'

/** 成员上限，含户主（PRD §5.1 第 7 行：第 9 人 100% 被拒） */
export const MEMBER_LIMIT = 8

/**
 * 邀请码有效期 24h（PRD §5.1 第 8 行：超 24h 100% 失效）。
 *
 * `INVITE_TTL_S` 只是给 e2e 缩短 TTL 用的口子（`member-e2e.mjs` 起第二个实例验证
 * "超时失效"），**生产不设这个变量**；默认值就是产品口径的 24 小时。
 */
export const INVITE_TTL_S = Number(process.env.INVITE_TTL_S || 24 * 3600)

/** 命令的三态执行结果 —— 与固件 `cmd_exec.h:140-144` 的 `CE_ACK_*` 一一对应 */
export type CommandResult = 'displayed' | 'failed' | 'ignored'

/**
 * 「未切换」的原因白名单。
 * 与迁移 `pending_commands_result_reason_check` 逐字一致：库里存不进来的值，
 * 类型里也不许出现（否则客户端会为一个永远为 null 的分支写文案）。
 */
export type CommandResultReason =
  | 'busy_watching'
  | 'superseded'
  | 'unsupported'
  | 'asset_gone'
  | 'storage_full'
  | 'decode_failed'

export const COMMAND_RESULT_REASONS: readonly CommandResultReason[] = [
  'busy_watching',
  'superseded',
  'unsupported',
  'asset_gone',
  'storage_full',
  'decode_failed'
]

/**
 * reason 白名单校验。未知值一律当 `null`（不报错）：
 * 老固件不传 reason、新固件的 reason 也可能比云端文案先上线，
 * 让一条脏字段把整个 ack 打成 400 会把「回执」这条链路变成风险源（规则 R-5）。
 */
export function asCommandResultReason(value: unknown): CommandResultReason | null {
  if (typeof value !== 'string') return null
  return (COMMAND_RESULT_REASONS as readonly string[]).includes(value)
    ? (value as CommandResultReason)
    : null
}

/**
 * 「我最近那条 show_assets 命令怎么样了」——第二个视角，**不过滤 ack**。
 *
 * `expired` 的判据是「`expires_at <= now()` 且未 ack」：已 ack 的命令即便过了 TTL，
 * 也不是"过期未执行"，把它标成过期会把一条明确的失败/成功谎报成"还没送到"。
 */
export interface LastCommand {
  command_id: string
  asset_id: string | null
  created_at: string
  acked_at: string | null
  result: CommandResult | null
  /** 未切换的具体原因；老固件 / 未知值 → null（客户端走兜底文案） */
  reason: CommandResultReason | null
  /** expires_at <= now() 且未 ack：这条命令已不可能再被执行 */
  expired: boolean
}

/** 单台设备的云端视图 */
export interface DeviceSummary {
  device_id: string
  /**
   * 设备硬件序列号（BLE INFO 里上报的同一个值）。
   * 绑定页必须靠它确认「云端这台」就是「手上这台」：只按数量判断时，
   * 家庭已有旧相框会让第二台在 claim 完成前就被误判成绑定成功。
   */
  sn: string | null
  name: string
  online: boolean
  fw: string | null
  cache: { count: number; bytes: number }
  last_seen_at: string | null
  /**
   * 云端认为的当前展示；从未成功下发过命令时为 null。语义不变，仅补 command_id。
   *
   * **失败不吞上一张**：最近一条 ack 是 `failed` 时，这里仍是上一次**成功展示**的那张
   * （见 `household.service.nowShowing()` 的 WHERE 只留 displayed），
   * 因为屏上此刻确实还亮着它。
   */
  now_showing: { asset_id: string; thumb_url: string; since: string; command_id: string } | null
  /** 最近一条 show_assets 命令的真实状态（不过滤 ack）；从未下发过 show_assets 时为 null */
  last_command: LastCommand | null
}

/** `/v1/households/me` 的 members[] 一项 */
export interface MemberSummary {
  user_id: string
  role: MemberRole
  display_name: string
  /** 是否是发起本次请求的人（客户端据此渲染「我」与「退出/移除」入口） */
  is_self: boolean
  joined_at: string
}

/** `/v1/households/me` 的完整响应（显示轮询链路，字段只增不改） */
export interface HouseholdSummary {
  name: string
  members: MemberSummary[]
  /** 活跃成员数，与 members.length 恒等；单列出来是因为客户端要显示「n/8」 */
  member_count: number
  member_limit: number
  devices: DeviceSummary[]
}
