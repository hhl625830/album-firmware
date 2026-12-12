/**
 * command.service.ts — 命令队列与下发
 *
 * 只有一条路径：**写 pending_command（带单调 generation）**，设备自己来拉。
 * 服务端从不把图片 URL 塞进命令（技术方案 §7），设备取到命令后再单独换 L1 短时效凭证。
 *
 * 为什么单独成模块而不是塞进 device：配对/绑定是「设备生命周期」，
 * 命令是「会话级动作」，两者变更频率和测试面完全不同，混在一起最容易互相牵连。
 */
import { Injectable } from '@nestjs/common'
import { randomUUID } from 'node:crypto'
import {
  DEFAULT_QUIET_HOURS,
  PLAYLIST_MAX,
  SLIDESHOW_INTERVAL_MS,
  SLIDESHOW_MAX_MS,
  SLIDESHOW_MIN_MS
} from '../album/album.config'
import { AlbumService } from '../album/album.service'
import { Db } from '../common/db'
import type { QueryFn } from '../common/db'
import { badRequest, notFound } from '../common/http'
import type { CommandResult, CommandResultReason } from '../household/household.types'
import { asCommandResultReason } from '../household/household.types'
import { MqttNudgeService } from '../mqtt/mqtt-nudge.service'

const ONLINE_WINDOW_S = Number(process.env.DEVICE_ONLINE_WINDOW_S || 120)
const MAX_TTL_S = 7 * 24 * 3600
const DEFAULT_TTL_S = 24 * 3600
/** 免打扰时间格式 HH:MM（24h）；来源：架构 §4.4 display_config 示例 */
const HHMM_RE = /^([01]\d|2[0-3]):[0-5]\d$/

/**
 * 「作废未执行命令」的唯一 SQL。两个入口（事务内 / 事务外）共用同一段文本：
 * 两处各写一份，改一处忘另一处就是"解绑作废了、解散没作废"这类沉默的漏。
 *
 * `$2::uuid IS NULL` → 整户；给定 device_id → 只这一台（见方法注释）。
 */
const VOID_PENDING_SQL = `UPDATE pending_commands
     SET expires_at = now()
   WHERE household_id = $1
     AND ($2::uuid IS NULL OR device_id = $2::uuid)
     AND acked_at IS NULL
     AND expires_at > now()
   RETURNING id`

interface QuietHours {
  start: string
  end: string
}

/** devices.prefs 里的值可能被小程序写坏；坏值一律回退冻结缺省，不把错误消息发给设备 */
function quietHoursOf(prefs: unknown): QuietHours {
  const raw = (prefs as { quiet_hours?: unknown } | null)?.quiet_hours as
    | Partial<QuietHours>
    | undefined
  if (
    raw &&
    typeof raw.start === 'string' &&
    typeof raw.end === 'string' &&
    HHMM_RE.test(raw.start) &&
    HHMM_RE.test(raw.end)
  ) {
    return { start: raw.start, end: raw.end }
  }
  return { start: DEFAULT_QUIET_HOURS.start, end: DEFAULT_QUIET_HOURS.end }
}

/**
 * 轮播间隔的**运维分档开关**：`devices.prefs.slideshow_interval_ms`。
 *
 * 为什么需要：G07 的轮播标定要在同一台真机上逐档观测（15s / 30s / 60s）。
 * 若只能改固件常量，每档都要重编译重烧录，观测一次要几分钟且换档过程本身
 * 会干扰「手动翻页后是否被覆盖」的判断。而「云端覆盖固件默认值」本来就是
 * 已设计好的路径（display_config.slideshow.interval_ms，0 = 走固件常量），
 * 这里只是把它接上一个可写入口 —— **不改产品接口、不加用户可见设置**。
 *
 * 缺省/坏值一律回到 0（走固件常量），非零夹紧到与固件同一区间，
 * 绝不让云端下发一个设备会静默夹紧到别处的值。
 *
 * 导出仅为单测：夹紧规则属「云端与固件必须同口径」的契约，值得单独钉死。
 */
export function slideshowIntervalOf(prefs: unknown): number {
  const raw = (prefs as { slideshow_interval_ms?: unknown } | null)?.slideshow_interval_ms
  const n = typeof raw === 'number' ? raw : Number(raw)
  if (!Number.isFinite(n) || n <= 0) {
    return SLIDESHOW_INTERVAL_MS
  }
  return Math.min(Math.max(Math.floor(n), SLIDESHOW_MIN_MS), SLIDESHOW_MAX_MS)
}

export interface DisplayInput {
  asset_id: string
  display_policy?: string | null
  ttl_s?: number
  turn_id?: string | null
}

@Injectable()
export class CommandService {
  constructor(
    private readonly db: Db,
    private readonly albums: AlbumService,
    private readonly nudge: MqttNudgeService
  ) {}

  /**
   * 设备拉取待执行命令；顺带刷新在线时间（心跳的另一种形式）。
   *
   * display_config 是本响应的**新增可选字段**，不是命令：不进 pending_commands、
   * 不需要 ack、不写库，设备存 RAM 断电即失，下次轮询自然恢复。
   * commands 数组逐字段保持历史形状，设备执行机一字不改。
   */
  async pending(deviceId: string, householdId: string) {
    const device = await this.db.one<{ id: string; cmd_generation: string; prefs: unknown }>(
      'SELECT id, cmd_generation, prefs FROM devices WHERE id = $1 AND household_id = $2 AND unbound_at IS NULL',
      [deviceId, householdId]
    )
    if (!device) throw notFound('DEVICE_NOT_FOUND', '设备不存在或已解绑')

    await this.db.query('UPDATE devices SET last_seen_at = now() WHERE id = $1', [deviceId])

    const rows = await this.db.query<any>(
      /*
       * `AND household_id = $3` 是 V1.7 补上的**跨户隔离**条件（风险 R-7）。
       *
       * 少了它：设备解绑后被另一户 claim 走，而旧户还有未 ack 的命令留在表里
       * （按 device_id 查就能查到）→ 新户设备第一次轮询就把旧户命令拉走。
       * 拿不到图（凭证换出 404）但会在设备上刷一次失败，也直接违反"跨户 = 0"的表述。
       * 解绑时作废 pending（voidPendingForHouseholdInTx）是第一道闸，这一条是第二道。
       */
      `SELECT id, type, payload, generation, created_at
         FROM pending_commands
        WHERE device_id = $1 AND household_id = $3 AND acked_at IS NULL AND expires_at > now()
          AND generation <= $2
        ORDER BY generation ASC
        LIMIT 20`,
      [deviceId, device.cmd_generation, householdId]
    )

    if (rows.length) {
      await this.db.query(
        'UPDATE pending_commands SET delivered_at = COALESCE(delivered_at, now()) WHERE id = ANY($1::uuid[])',
        [rows.map((r) => r.id)]
      )
    }

    const templateId = await this.albums.activeTemplate(householdId)
    const playlist = templateId ? await this.albums.playlist(householdId, templateId, PLAYLIST_MAX) : []

    return {
      commands: rows.map((r) => ({
        command_id: r.id,
        generation: Number(r.generation),
        type: r.type,
        asset_ids: r.payload?.asset_ids || [],
        display_policy: r.payload?.display_policy || null,
        ts: new Date(r.created_at).toISOString()
      })),
      display_config: {
        quiet_hours: quietHoursOf(device.prefs),
        // 0 = 走固件常量；G07 分档实测时由 devices.prefs 覆盖（见 slideshowIntervalOf）
        slideshow: { interval_ms: slideshowIntervalOf(device.prefs) },
        album: { template_id: templateId, playlist },
        // 缺省空组 = 回退完整适配；只有 asset_id，无 URL / 字节
        portrait_pairs: []
      }
    }
  }

  /**
   * 设备回执三态 + 可选原因（T26）。
   *
   * `reason` 是**可选**字段：老固件不传 → 存 NULL → 客户端走兜底文案，
   * 与今天逐字节等价（规则 R-5）。未知值同样存 NULL，绝不让一条脏字段
   * 把整个 ack 打成 400 —— 回执链路断了，小程序就永远停在"已受理"。
   *
   * `displayed` 一律不带 reason：能显示就没有"没显示的原因"，
   * 留着会出现"已显示 + 因为相框忙"这种自相矛盾的一屏。
   */
  async ack(
    deviceId: string,
    householdId: string,
    commandId: string,
    result: CommandResult = 'displayed',
    reason: CommandResultReason | null = null
  ) {
    const normalizedReason: CommandResultReason | null = result === 'displayed' ? null : reason

    const row = await this.db.one<{ generation: string }>(
      `UPDATE pending_commands
          SET acked_at = now(), execution_result = $4, execution_result_reason = $5
        WHERE id = $1 AND device_id = $2 AND household_id = $3 AND acked_at IS NULL
        RETURNING generation`,
      [commandId, deviceId, householdId, result, normalizedReason]
    )
    if (!row) {
      // 重复 ack 幂等成功：设备重启后重放 ack 不该报错
      const exists = await this.db.one<{
        id: string
        execution_result: string | null
        execution_result_reason: string | null
      }>(
        `SELECT id, execution_result, execution_result_reason
           FROM pending_commands WHERE id = $1 AND device_id = $2 AND household_id = $3`,
        [commandId, deviceId, householdId]
      )
      if (!exists) throw notFound('COMMAND_NOT_FOUND', '命令不存在')
      const stored = exists.execution_result || 'displayed'
      return {
        command_id: commandId,
        acked: true,
        result: stored,
        reason: asReasonOf(stored, exists.execution_result_reason)
      }
    }

    await this.db.query(
      'UPDATE devices SET acked_generation = GREATEST(acked_generation, $2) WHERE id = $1',
      [deviceId, Number(row.generation)]
    )
    return {
      command_id: commandId,
      acked: true,
      generation: Number(row.generation),
      result,
      reason: normalizedReason
    }
  }

  /**
   * 作废「指向某张已删照片」的未执行命令。
   *
   * 不做这一步的后果：用户删了照片，队列里那条还没被拉走的 show_assets 仍然在，
   * 相框一上线先拉到它 → 换取图凭证 404 → 走致命失败分支。云端早就知道这张没了，
   * 却让设备白跑一趟、把屏幕刷成错误态。
   *
   * 只作废、不 ack：ack 的语义是「设备确认执行过」，这里设备根本没执行。
   * 置 `expires_at = now()` 让它不再出现在 pending 里，原始记录仍可追溯。
   */
  async voidPendingForAsset(householdId: string, assetId: string): Promise<number> {
    const rows = await this.db.query<{ id: string }>(
      `UPDATE pending_commands
          SET expires_at = now()
        WHERE household_id = $1
          AND acked_at IS NULL
          AND expires_at > now()
          AND type = 'show_assets'
          AND payload->'asset_ids'->>0 = $2
        RETURNING id`,
      [householdId, assetId]
    )
    return rows.length
  }

  /**
   * 作废「整户 / 整台设备」的未执行命令（T25）。
   *
   * 两个触发点，语义不同但动作一样（置 `expires_at = now()`，不 ack）：
   *   - **解绑**：设备即将/已经不在本户，队列里指向本户照片的命令必须立刻作废，
   *     否则换户窗口内它会被新户设备拉走（风险 R-7）。
   *   - **解散**：整户照片都没了，队列里的东西一条都不该再被执行。
   *
   * 为什么传入 `deviceId` 时只作废这一台：`unbind` 是**单台设备**的动作，
   * 一户两台相框时把另一台的待执行命令一起吞掉，是制造"点了没反应"的 bug。
   * 传入 null 才是"整户"（解散用）。
   *
   * 只作废、不 ack：ack 的语义是「设备确认执行过」，这里设备根本没执行。
   */
  async voidPendingForHousehold(householdId: string, deviceId: string | null = null): Promise<number> {
    const rows = await this.db.query<{ id: string }>(VOID_PENDING_SQL, [householdId, deviceId])
    return rows.length
  }

  /**
   * 同上，但在调用方的事务里执行（`device.service.unbind` 要求"解绑"与"作废队列"
   * 原子完成：只解绑不作废会留下跨户可拉的命令，只作废不解绑会让设备继续轮询到命令）。
   */
  async voidPendingForHouseholdInTx(
    q: QueryFn,
    householdId: string,
    deviceId: string | null = null
  ): Promise<{ id: string }[]> {
    return q<{ id: string }>(VOID_PENDING_SQL, [householdId, deviceId])
  }

  /**
   * claim / 转赠成功后写一条 `purge_all`（T25）。
   *
   * 为什么需要双保险：设备解绑时自己会清本地缓存（`app_photo.c` 的
   * `cache_purge_household()`），但**离线解绑**的设备根本没收到过那次清理指令；
   * 它上线后第一件事是换令牌拿到新户身份，此时一条 `purge_all` 能保证
   * "旧户照片的缩略图缓存"不会成为下一张被 `photo_restore_last()` 捞出来的图。
   *
   * `generation` 必须 > 设备当前代次：claim 时 `cmd_generation` 已被重置为 0，
   * 这里再 +1 → 命令代次 1，设备一上线就能拉到（fresh）。
   * 固件 `cmd_exec.c:108` 已原生识别 `CE_TYPE_PURGE_ALL`，payload 不需要 asset_ids。
   */
  async enqueuePurgeAllInTx(q: QueryFn, householdId: string, deviceId: string): Promise<string> {
    const bumped = await q<{ cmd_generation: string }>(
      'UPDATE devices SET cmd_generation = cmd_generation + 1 WHERE id = $1 RETURNING cmd_generation',
      [deviceId]
    )
    const generation = Number(bumped[0]?.cmd_generation || 1)
    const commandId = randomUUID()
    await q(
      `INSERT INTO pending_commands (id, household_id, device_id, type, payload, generation, expires_at)
       VALUES ($1, $2, $3, 'purge_all', $4, $5, now() + ($6 || ' seconds')::interval)`,
      [commandId, householdId, deviceId, JSON.stringify({ reason: 'household_changed' }), generation, String(DEFAULT_TTL_S)]
    )
    return commandId
  }

  /** 同上的非事务入口（claim 的子事务外补发，失败不影响已成功的绑定） */
  async enqueuePurgeAll(householdId: string, deviceId: string): Promise<string> {
    return this.db.tx((q) => this.enqueuePurgeAllInTx(q, householdId, deviceId))
  }

  /**
   * 下发展示：202 受理。
   *
   * 「受理」= 命令进队列，不保证设备已显示。离线照样受理，设备上线后自己拉。
   * 同一张图若已是该设备最新未 ack 的命令，直接复用、不再递增 generation ——
   * 连点不该把设备刷成一串空转命令。
   */
  async display(householdId: string, deviceId: string, input: DisplayInput) {
    const policy = input.display_policy || 'single'
    if (policy !== 'single') throw badRequest('INVALID_ARGUMENT', '本期只支持 display_policy=single')
    const ttl = input.ttl_s && input.ttl_s > 0 ? Math.min(input.ttl_s, MAX_TTL_S) : DEFAULT_TTL_S

    const result = await this.db.tx(async (q) => {
      const device = (
        await q<{ id: string; last_seen_at: Date | null }>(
          `SELECT id, last_seen_at FROM devices
            WHERE id = $1 AND household_id = $2 AND unbound_at IS NULL FOR UPDATE`,
          [deviceId, householdId]
        )
      )[0]
      if (!device) throw notFound('DEVICE_NOT_FOUND', '设备不存在或已解绑')

      const asset = (
        await q<{ id: string }>(
          `SELECT id FROM assets
            WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL AND upload_status = 'verified'`,
          [input.asset_id, householdId]
        )
      )[0]
      if (!asset) throw notFound('ASSET_NOT_FOUND', '照片不存在或尚未上传完成')

      const latest = (
        await q<{ id: string; generation: string; payload: any; expires_at: Date; created_at: Date }>(
          /*
           * `AND household_id = $2` 是**纵深防御**，不是修漏洞：
           * 上面那句 `SELECT ... FROM devices WHERE id=$1 AND household_id=$2` 已经挡住了
           * 跨户 device_id，所以这条查询在今天不可利用（改前改后行为一样）。
           * 但 `pending()` / `nowShowing()` / `lastCommands()` 三处都带 household_id，
           * 唯独这里不带 —— 一个"哪几句带了户号"要靠记忆的代码库，迟早有一句会漏。
           * 判据统一成"凡查 pending_commands 必带 household_id"，就不需要记忆了。
           */
          `SELECT id, generation, payload, expires_at, created_at FROM pending_commands
            WHERE device_id = $1 AND household_id = $2
              AND acked_at IS NULL AND expires_at > now()
            ORDER BY generation DESC LIMIT 1`,
          [deviceId, householdId]
        )
      )[0]

      if (
        latest &&
        latest.payload?.asset_ids?.[0] === input.asset_id &&
        latest.payload?.display_policy === policy
      ) {
        return {
          command_id: latest.id,
          generation: Number(latest.generation),
          accepted: true,
          device_online: this.isOnline(device.last_seen_at),
          expires_at: new Date(latest.expires_at).toISOString(),
          // 重复点击必须返回**原命令的**受理时刻，否则客户端拿到错误的"晚到确认"时间栅栏
          created_at: new Date(latest.created_at).toISOString(),
          duplicate: true
        }
      }

      const bumped = await q<{ cmd_generation: string }>(
        'UPDATE devices SET cmd_generation = cmd_generation + 1 WHERE id = $1 RETURNING cmd_generation',
        [deviceId]
      )
      const generation = Number(bumped[0].cmd_generation)
      const commandId = randomUUID()

      const inserted = (
        await q<{ created_at: Date }>(
          `INSERT INTO pending_commands (id, household_id, device_id, type, payload, generation, expires_at)
         VALUES ($1, $2, $3, 'show_assets', $4, $5, now() + ($6 || ' seconds')::interval)
         RETURNING created_at`,
          [
            commandId,
            householdId,
            deviceId,
            JSON.stringify({
              asset_ids: [input.asset_id],
              display_policy: policy,
              turn_id: input.turn_id || null
            }),
            generation,
            String(ttl)
          ]
        )
      )[0]

      return {
        command_id: commandId,
        generation,
        accepted: true,
        device_online: this.isOnline(device.last_seen_at),
        expires_at: new Date(Date.now() + ttl * 1000).toISOString(),
        // 服务端时钟的受理时刻：客户端用它做"晚到 ack"的时间栅栏（since >= created_at）。
        // 复用同批 INSERT 的 now()，保证与数据库写入时刻一致。
        created_at: new Date(inserted.created_at).toISOString(),
        duplicate: false
      }
    })

    // 加速链路：事务已提交，202 已定局。nudge 绝不 await，duplicate 也发（旧 nudge 可能丢了）。
    void this.nudge.publish(deviceId)
    return result
  }

  private isOnline(lastSeen: Date | null): boolean {
    if (!lastSeen) return false
    return Date.now() - new Date(lastSeen).getTime() <= ONLINE_WINDOW_S * 1000
  }
}

/** 重复 ack 的回带：displayed 不带原因（能显示就没有"没显示的原因"） */
function asReasonOf(result: string, raw: string | null): CommandResultReason | null {
  if (result === 'displayed') return null
  return asCommandResultReason(raw)
}
