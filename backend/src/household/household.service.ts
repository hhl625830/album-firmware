/**
 * household.service.ts — 家庭摘要
 *
 * 设备在线判定不存布尔值，按 last_seen_at 是否落在窗口内算：
 * 存布尔就要有人负责「过期置 false」，这一层少一个定时任务就少一类竞态。
 *
 * `now_showing` 的语义见 nowShowing()：它是**云端知道的最后一次成功展示**，
 * 不是设备实时截图 —— 设备断电重启后本地仍显示旧图，服务端无从得知。
 */
import { Injectable } from '@nestjs/common'
import { Db } from '../common/db'
import { StorageService } from '../common/storage'
import {
  DeviceSummary,
  HouseholdSummary,
  LastCommand,
  MEMBER_LIMIT,
  MemberSummary,
  asCommandResultReason
} from './household.types'

const ONLINE_WINDOW_S = Number(process.env.DEVICE_ONLINE_WINDOW_S || 120)
const GET_TTL_S = Number(process.env.GET_TTL_S || 900)

export type { DeviceSummary, LastCommand }

@Injectable()
export class HouseholdService {
  constructor(private readonly db: Db, private readonly storage: StorageService) {}

  /**
   * 家庭摘要（显示轮询链路：2/6/14/30s）。
   *
   * 一次请求内固定四条查询，与成员数/设备数**无关**：
   *   ① households  ② members（活跃行，≤8 条）  ③ devices  ④(⑤) 两台设备级的
   *   命令视角，一次 `DISTINCT ON` 取全部设备的最新行，不按设备循环发查询。
   *
   * `selfUserId` 只用于渲染 `is_self`，不参与任何过滤 —— 授权判据在 MemberGuard，
   * 这里按 household_id 取数就已经在租户边界内了。
   */
  async summary(householdId: string, selfUserId = ''): Promise<HouseholdSummary> {
    const household = await this.db.one<{ id: string; name: string }>(
      'SELECT id, name FROM households WHERE id = $1',
      [householdId]
    )

    const members = await this.db.query<{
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

    const devices = await this.db.query<any>(
      `SELECT id, sn, name, fw, cache_count, cache_bytes, last_seen_at
         FROM devices WHERE household_id = $1 AND unbound_at IS NULL
        ORDER BY bound_at`,
      [householdId]
    )

    const now = Date.now()
    const deviceIds = devices.map((d) => d.id)
    // 两个视角并行取，同一批 IO：避免为每台设备各发两条查询。
    const [showing, lastCommands] = await Promise.all([
      this.nowShowing(householdId, deviceIds),
      this.lastCommands(householdId, deviceIds)
    ])

    const memberViews: MemberSummary[] = members.map((m) => ({
      user_id: m.user_id,
      role: m.role === 'owner' ? 'owner' : 'member',
      display_name: m.display_name || '',
      is_self: !!selfUserId && m.user_id === selfUserId,
      joined_at: new Date(m.created_at).toISOString()
    }))

    return {
      name: household?.name ?? '我的家',
      members: memberViews,
      member_count: memberViews.length,
      member_limit: MEMBER_LIMIT,
      devices: devices.map<DeviceSummary>((d) => {
        const seen = d.last_seen_at ? new Date(d.last_seen_at).getTime() : 0
        return {
          device_id: d.id,
          sn: d.sn ?? null,
          name: d.name,
          online: !!seen && now - seen <= ONLINE_WINDOW_S * 1000,
          fw: d.fw,
          cache: { count: d.cache_count || 0, bytes: Number(d.cache_bytes || 0) },
          last_seen_at: d.last_seen_at ? new Date(d.last_seen_at).toISOString() : null,
          now_showing: showing.get(d.id) || null,
          last_command: lastCommands.get(d.id) || null
        }
      })
    }
  }

  /**
   * 「云端认为的当前展示」。
   *
   * 只认 `acked_at` 非空的 show_assets 命令：ack 是设备唯一一次明确说「我执行了」。
   * 命令落库只代表受理 —— 首页缩略图若按「最近一条命令」取，相框离线时会显示一张
   * 从未亮过的照片，用户对着相框一看就发现小程序在骗他。
   *
   * 一次 `DISTINCT ON` 拿全部设备的最新 acked 命令，不按设备循环发查询。
   *
   * 照片已被删除（软删）时仍然返回它：设备缓存有淘汰阈值，删相册不等于设备立刻换图，
   * 相框上此刻多半还亮着这张。如实返回比假装「什么都没有」更接近用户看到的事实。
   */
  private async nowShowing(householdId: string, deviceIds: string[]) {
    const out = new Map<
      string,
      { asset_id: string; thumb_url: string; since: string; command_id: string }
    >()
    if (deviceIds.length === 0) return out

    /*
     * **过滤必须下沉进 WHERE，只留 displayed**（V1.7 缺陷 B）。
     *
     * 旧写法是「先 DISTINCT ON 取最近一条 acked，再在内存里把 failed 丢掉」，
     * 后果是：最近一条 acked 是 failed 时整行被丢 → `now_showing = null` →
     * 小程序说"屏上没有照片"，而屏上明明还亮着上一张成功展示的图。
     *
     * 正确语义是"最近一条**成功展示**的命令"，所以先把 failed/ignored 排在
     * DISTINCT ON 之外，让窗口里只剩 displayed：
     *   COALESCE(execution_result,'displayed') = 'displayed'
     * 老固件（三态齐全但历史行可能 NULL）仍按 displayed 处理，与今天一致。
     *
     * `household_id` 也是硬要求（注释早就声明了，SQL 以前漏了）：命令表里若残留
     * 跨户脏数据，这一层是最后一道不能把图漏出去的闸。
     */
    const rows = await this.db.query<any>(
      `SELECT DISTINCT ON (device_id) device_id, id, payload, acked_at
         FROM pending_commands
        WHERE device_id = ANY($1::uuid[])
          AND household_id = $2
          AND type = 'show_assets'
          AND acked_at IS NOT NULL
          AND COALESCE(execution_result, 'displayed') = 'displayed'
        ORDER BY device_id, acked_at DESC, id DESC`,
      [deviceIds, householdId]
    )

    const pairs = rows
      .map((r) => ({
        deviceId: r.device_id as string,
        assetId: r.payload?.asset_ids?.[0] as string,
        since: r.acked_at as Date,
        commandId: r.id as string
      }))
      .filter((r) => !!r.assetId)
    if (pairs.length === 0) return out

    // 限定 household_id 是第二道锁：assets 也按户取，跨户脏数据一律不出图
    const assets = await this.db.query<any>(
      'SELECT id, layers FROM assets WHERE id = ANY($1::uuid[]) AND household_id = $2',
      [pairs.map((p) => p.assetId), householdId]
    )
    const layers = new Map<string, any>(assets.map((a) => [a.id, a.layers]))

    for (const p of pairs) {
      const key = layers.get(p.assetId)?.L2?.key
      out.set(p.deviceId, {
        asset_id: p.assetId,
        thumb_url: key ? this.storage.presignGet(key, GET_TTL_S) : '',
        since: new Date(p.since).toISOString(),
        command_id: p.commandId
      })
    }
    return out
  }

  /**
   * 「我最近那条命令怎么样了」——**不过滤 ack** 的第二个视角。
   *
   * 一次 `DISTINCT ON (device_id)` 取每台设备最近一条 show_assets，ack 与否都算：
   * 这是唯一能如实回答 failed / ignored / 过期（未 ack）的地方。
   * 与 `nowShowing` 同时发起、共用同一批 IO，但**绝不合并成一个字段** ——
   * 一个字段无法同时表达"屏上是什么"和"我的命令结束了没有"。
   *
   * `ORDER BY device_id, created_at DESC, generation DESC, id DESC`：同毫秒两条命令时，
   * 只按 created_at 排序是非确定的（库可以任选一条）。generation 是设备内严格递增的，
   * 用它兜底才能保证 202 刚受理的新命令立刻成为 last_command（result:null）——
   * 否则小程序 display-state.js:82 会把上一条 displayed 误判成"本次已上屏"。
   *
   * 限定 household_id 是硬要求（跨户安全），device_id 又都在本户设备列表内，双保险。
   */
  private async lastCommands(householdId: string, deviceIds: string[]) {
    const out = new Map<string, LastCommand>()
    if (deviceIds.length === 0) return out

    const rows = await this.db.query<any>(
      `SELECT DISTINCT ON (device_id)
              device_id, id, payload, created_at, acked_at, expires_at,
              execution_result, execution_result_reason
         FROM pending_commands
        WHERE device_id = ANY($1::uuid[]) AND household_id = $2 AND type = 'show_assets'
        ORDER BY device_id, created_at DESC, generation DESC, id DESC`,
      [deviceIds, householdId]
    )

    const nowMs = Date.now()
    for (const r of rows) {
      const ackedAt = r.acked_at ? new Date(r.acked_at).toISOString() : null
      const rawResult = r.execution_result as string | null
      const result: LastCommand['result'] =
        rawResult === 'displayed' || rawResult === 'failed' || rawResult === 'ignored'
          ? rawResult
          : null
      out.set(r.device_id as string, {
        command_id: r.id as string,
        asset_id: (r.payload?.asset_ids?.[0] as string) || null,
        created_at: new Date(r.created_at).toISOString(),
        acked_at: ackedAt,
        result,
        /*
         * reason 只对"未切换"有意义：displayed 的行即便库里有值（脏数据/重放），
         * 也不该把原因带给客户端，否则会出现"已显示 + 因为相框忙"这种自相矛盾的一屏。
         */
        reason: result === 'displayed' ? null : asCommandResultReason(r.execution_result_reason),
        // 过期判定：expires_at <= now() 且未 ack（已 ack 的命令即便过了 TTL 也不算"过期未执行"）
        expired: ackedAt === null && new Date(r.expires_at).getTime() <= nowMs
      })
    }
    return out
  }
}
