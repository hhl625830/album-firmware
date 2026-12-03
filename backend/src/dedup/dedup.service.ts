/**
 * dedup.service.ts — A06 同户感知哈希候选组查询。
 *
 * 只读：查本户未删除、已 verified、已带 perceptual_hash 的资产，按冻结阈值
 * 聚合候选组。**绝不自动删除**；用户确认删除仍复用 AssetService.remove()
 * （tombstone + 作废 pending + 物理清除三层对象）。
 *
 * 隔离：SQL 恒带 household_id=$1，并在 withHousehold 事务内执行；返回前再按
 * 本户资产白名单二次校验。存量 perceptual_hash IS NULL 的资产不补算、不参与。
 */
import { Injectable } from '@nestjs/common'
import { Db } from '../common/db'
import { PHASH_CONFIG } from './phash.config'
import { buildDuplicateGroups, type PhashAssetRow } from './phash'
import type { DuplicateGroup } from './dedup.types'

interface DedupRow {
  id: string
  perceptual_hash: string | null
  bytes: string | number | null
  media_type: string | null
  favorite: boolean | null
  captured_at: Date | string | null
  created_at: Date | string
}

export interface DuplicateCandidatesResult {
  groups: DuplicateGroup[]
  threshold: number
}

@Injectable()
export class DedupService {
  constructor(private readonly db: Db) {}

  async list(householdId: string): Promise<DuplicateCandidatesResult> {
    const rows = await this.db.withHousehold(householdId, async (q) => {
      const found = await q<DedupRow>(
        `SELECT id, perceptual_hash, bytes, media_type, favorite, captured_at, created_at
           FROM assets
          WHERE household_id = $1
            AND deleted_at IS NULL
            AND upload_status = 'verified'
            AND perceptual_hash IS NOT NULL
          ORDER BY id`,
        [householdId]
      )

      // 返回前按本户资产白名单二次校验：任何越户行在这里被丢弃，绝不进入分组。
      if (!found.length) return []
      const ids = found.map((r) => r.id)
      const owned = await q<{ id: string }>(
        `SELECT id FROM assets
          WHERE household_id = $1 AND deleted_at IS NULL AND upload_status = 'verified'
            AND id = ANY($2::uuid[])`,
        [householdId, ids]
      )
      const allowed = new Set(owned.map((r) => r.id))
      return found.filter((r) => allowed.has(r.id))
    })

    const mapped: PhashAssetRow[] = rows.map((r) => ({
      id: r.id,
      perceptual_hash: r.perceptual_hash || '',
      bytes: Number(r.bytes) || 0,
      media_type: r.media_type,
      favorite: r.favorite === true,
      captured_at: r.captured_at ? new Date(r.captured_at).toISOString() : null,
      created_at: new Date(r.created_at).toISOString()
    }))

    return {
      groups: buildDuplicateGroups(mapped, PHASH_CONFIG.threshold),
      threshold: PHASH_CONFIG.threshold
    }
  }
}
