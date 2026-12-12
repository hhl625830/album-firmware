/**
 * privacy.service.ts — 地点索引的服务端真源（PRD §5.3 / 架构 §3.5）
 *
 * 闭环只有一句：**关 = 置关 + 清空 + epoch+1，一个事务**。
 *
 * 为什么必须是同一个事务：迁移不在事务里是 DB 层的约束，业务状态变更不是 ——
 * 置关成功而清空失败，界面显示"已关闭"但粗地名还躺在库里，用户以为清掉了；
 * 清空成功而置关失败，下次上传又把地名写回来。两者只能同生共死。
 *
 * 幂等：重复 `PUT {false}` 时第一条 UPDATE 命中 0 行 → `cleared=0`、**epoch 不变**，
 * 也不会把 `cleared_at` 推到今天（§5.3 第 3 行"旧地名保持已清空"由此递推成立）。
 *
 * 唯一 resolver 的禁令同样适用于本文件：本文件是**唯一**允许出现
 * `place_index_enabled` 字面量的地方（另一个是 place-index.policy.ts，同目录）。
 */
import { Injectable, Logger } from '@nestjs/common'
import type { QueryFn } from '../common/db'
import { Db } from '../common/db'
import { forbidden } from '../common/http'
import type { MemberActor } from '../member/member.types'
import type { IndexPolicy } from './place-index.policy'
import { resolveIndexPolicy } from './place-index.policy'

export interface PrivacyView {
  place_index: {
    enabled: boolean
    epoch: number
    updated_at: string | null
    cleared_at: string | null
    /** 授权粒度恒为家庭级；设备级是 PRD 明确砍掉的能力，不预留假字段 */
    scope: 'household'
  }
}

export interface PrivacySetResult {
  place_index: PrivacyView['place_index']
  cleared: number
}

interface PrivacyRow {
  place_index_enabled: boolean | null
  place_index_epoch: string | number | null
  place_index_updated_at: Date | null
  place_index_cleared_at: Date | null
}

@Injectable()
export class PrivacyService {
  private readonly logger = new Logger('privacy')

  constructor(private readonly db: Db) {}

  /** GET /v1/households/privacy：只读视图，不随 /me 的秒级轮询出网 */
  async get(householdId: string): Promise<PrivacyView> {
    return this.db.tx((q) => this.viewOf(q, householdId))
  }

  /** 仅给写入闸/读取闸用的轻量视图（只有 enabled + epoch） */
  async policy(householdId: string): Promise<IndexPolicy> {
    return resolveIndexPolicy(this.db.query.bind(this.db) as QueryFn, householdId)
  }

  /**
   * PUT /v1/households/privacy —— owner-only。
   *
   * `client_epoch` 是兼容字段：老客户端不传也能切换；传了也不会被用来"抢锁"
   * （两个 owner 同时操作由 last-write-wins 处理，不给用户制造 409）。
   */
  async setEnabled(
    householdId: string,
    actor: MemberActor,
    enabled: boolean,
    clientEpoch: number | null = null
  ): Promise<PrivacySetResult> {
    if (actor.role !== 'owner') throw forbidden('OWNER_ONLY', '只有户主可以修改家庭隐私设置')

    const result = enabled
      ? await this.db.tx((q) => this.enableTx(q, householdId, actor.userId))
      : await this.db.tx((q) => this.disableTx(q, householdId, actor.userId))

    this.logger.log(
      `place_index_set household=${householdId} enabled=${enabled} client_epoch=${clientEpoch ?? 'null'} cleared=${result.cleared}`
    )
    return result
  }

  /**
   * `DELETE /v1/geo/places` 的兼容别名：老客户端调用它时并没有"户主"概念，
   * 所以这里**不做角色校验**，但转调的是同一个 disableTx —— 清空逻辑只有一份。
   */
  async clearPlaces(householdId: string): Promise<PrivacySetResult> {
    return this.db.tx((q) => this.disableTx(q, householdId, null))
  }

  /* --------------------------------------------------------------- 内部 */

  private async enableTx(
    q: QueryFn,
    householdId: string,
    actorUserId: string
  ): Promise<PrivacySetResult> {
    await q(
      `UPDATE households
          SET place_index_enabled = true,
              place_index_updated_at = now(), place_index_updated_by = $2
        WHERE id = $1 AND place_index_enabled IS DISTINCT FROM true`,
      [householdId, actorUserId]
    )
    // 开启不前移 epoch：关闭期间发的在途 ticket 仍带旧水位，写入闸据此丢弃（R-8）
    return { place_index: (await this.viewOf(q, householdId)).place_index, cleared: 0 }
  }

  private async disableTx(
    q: QueryFn,
    householdId: string,
    actorUserId: string | null
  ): Promise<PrivacySetResult> {
    /*
     * ① 置关并前进水位。`IS DISTINCT FROM false` 让重复关闭命中 0 行：
     *    epoch 不动、cleared=0、cleared_at 不被刷新（幂等的唯一执行点）。
     */
    const bumped = await q<{ place_index_epoch: string | number }>(
      `UPDATE households
          SET place_index_enabled = false,
              place_index_epoch = place_index_epoch + 1,
              place_index_updated_at = now(), place_index_updated_by = $2
        WHERE id = $1 AND place_index_enabled IS DISTINCT FROM false
        RETURNING place_index_epoch`,
      [householdId, actorUserId]
    )
    if (!bumped.length) {
      return { place_index: (await this.viewOf(q, householdId)).place_index, cleared: 0 }
    }

    const epoch = Number(bumped[0].place_index_epoch)

    /* ② 清本户全部粗地名（不碰 caption / search_text：那是画面描述，§3.7） */
    const cleared = await q<{ id: string }>(
      `UPDATE assets
          SET place_name = '', place_city = '', place_district = '', place_source = '',
              place_epoch = $2
        WHERE household_id = $1 AND deleted_at IS NULL
          AND (place_name <> '' OR place_city <> '' OR place_district <> '' OR place_source <> '')
        RETURNING id`,
      [householdId, epoch]
    )

    /* ③ 审计：最近一次全量清理时间 */
    await q('UPDATE households SET place_index_cleared_at = now() WHERE id = $1', [householdId])

    return { place_index: (await this.viewOf(q, householdId)).place_index, cleared: cleared.length }
  }

  private async viewOf(q: QueryFn, householdId: string): Promise<PrivacyView> {
    const rows = await q<PrivacyRow>(
      `SELECT place_index_enabled, place_index_epoch,
              place_index_updated_at, place_index_cleared_at
         FROM households WHERE id = $1`,
      [householdId]
    )
    const row = rows[0]
    return {
      place_index: {
        // 缺行 = 开启（与 resolver 同一口径，避免两处默认值漂移）
        enabled: row ? row.place_index_enabled !== false : true,
        epoch: Number(row?.place_index_epoch || 0),
        updated_at: row?.place_index_updated_at ? new Date(row.place_index_updated_at).toISOString() : null,
        cleared_at: row?.place_index_cleared_at ? new Date(row.place_index_cleared_at).toISOString() : null,
        scope: 'household'
      }
    }
  }
}
