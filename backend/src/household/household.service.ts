/**
 * household.service.ts — 家庭摘要
 *
 * 设备在线判定不存布尔值，按 last_seen_at 是否落在窗口内算：
 * 存布尔就要有人负责「过期置 false」，这一层少一个定时任务就少一类竞态。
 *
 * now_showing 的语义见 summary()：它是**云端知道的最后一次成功展示**，
 * 不是设备实时截图 —— 设备断电重启后本地仍显示旧图，服务端无从得知。
 */
import { Injectable } from '@nestjs/common'
import { Db } from '../common/db'
import { StorageService } from '../common/storage'

const ONLINE_WINDOW_S = Number(process.env.DEVICE_ONLINE_WINDOW_S || 120)
const GET_TTL_S = Number(process.env.GET_TTL_S || 900)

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
  /** 云端认为的当前展示；从未下发过成功命令时为 null */
  now_showing: { asset_id: string; thumb_url: string; since: string } | null
}

@Injectable()
export class HouseholdService {
  constructor(private readonly db: Db, private readonly storage: StorageService) {}

  async summary(householdId: string) {
    const household = await this.db.one<{ id: string; name: string }>(
      'SELECT id, name FROM households WHERE id = $1',
      [householdId]
    )

    const members = await this.db.query<{ user_id: string; role: string; created_at: Date }>(
      'SELECT user_id, role, created_at FROM members WHERE household_id = $1 ORDER BY created_at',
      [householdId]
    )

    const devices = await this.db.query<any>(
      `SELECT id, sn, name, fw, cache_count, cache_bytes, last_seen_at
         FROM devices WHERE household_id = $1 AND unbound_at IS NULL
        ORDER BY bound_at`,
      [householdId]
    )

    const now = Date.now()
    const showing = await this.nowShowing(householdId, devices.map((d) => d.id))
    return {
      name: household?.name ?? '我的家',
      members: members.map((m) => ({
        user_id: m.user_id,
        role: m.role,
        joined_at: new Date(m.created_at).toISOString()
      })),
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
          now_showing: showing.get(d.id) || null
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
    const out = new Map<string, { asset_id: string; thumb_url: string; since: string }>()
    if (deviceIds.length === 0) return out

    const rows = await this.db.query<any>(
      `SELECT DISTINCT ON (device_id) device_id, payload, acked_at, execution_result
         FROM pending_commands
        WHERE device_id = ANY($1::uuid[]) AND type = 'show_assets' AND acked_at IS NOT NULL
          AND COALESCE(execution_result, 'displayed') <> 'ignored'
        ORDER BY device_id, acked_at DESC`,
      [deviceIds]
    )

    const pairs = rows
      .filter((r) => r.execution_result !== 'failed')
      .map((r) => ({ deviceId: r.device_id as string, assetId: r.payload?.asset_ids?.[0] as string, since: r.acked_at as Date }))
      .filter((r) => !!r.assetId)
    if (pairs.length === 0) return out

    // 限定 household_id 是硬要求：命令表里若残留跨户脏数据，这一层也不能把图漏出去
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
        since: new Date(p.since).toISOString()
      })
    }
    return out
  }
}
