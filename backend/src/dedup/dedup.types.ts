/**
 * dedup.types.ts — A06 感知哈希候选组契约（骨架，候选组实现属 T05）
 *
 * 设计底线（架构 §4.5 / G05）：只产候选、绝不自动删除；不跨户；
 * keep_advice 与 reclaimable_bytes 是可选项，标定/统计在 T05 补齐。
 */

/** reason 当前只有感知哈希一种；文件 SHA 去重仍走 uploads/createTickets 的既有链路 */
export type DuplicateReason = 'perceptual_hash'

export interface DuplicateGroup {
  group_id: string
  asset_ids: string[]
  max_distance: number
  reason: DuplicateReason
  /** 建议保留的 asset_id 列表；最终删除必须由用户在确认接口显式选择 */
  keep_advice?: string[]
  /** 用户确认删除后可回收的字节数（只统计，不自动清理） */
  reclaimable_bytes?: number
}
