/**
 * phash.ts — A06 感知哈希候选组的确定性纯函数。
 *
 * 输入哈希由手机端对 L0 计算后随 tickets 上报（64bit dHash，16 位 hex）；
 * 后端不做图像解码、不引入 sharp、不补算存量资产。这里只做三件事：
 *   1. 校验/归一哈希字符串；
 *   2. 计算 64bit 汉明距离；
 *   3. 按冻结阈值把同户资产聚成候选组，并给出保留建议与可回收空间。
 *
 * 红线（G05）：候选组只作建议，绝不自动删除；删除仍由用户显式走既有
 * DELETE /v1/assets/{asset_id}。分组必须对输入顺序不敏感，group_id 只由
 * 组内 asset_id 派生，不含 household_id / 对象键 / 文件内容。
 */
import { createHash } from 'node:crypto'
import { PHASH_CONFIG } from './phash.config'
import type { DuplicateGroup } from './dedup.types'

export interface PhashAssetRow {
  id: string
  perceptual_hash: string
  bytes: number
  media_type: string | null
  favorite: boolean
  captured_at: string | null
  created_at: string
}

const HEX16 = /^[0-9a-f]{16}$/i

/** 16 位 hex 才有效；空值/非法值一律 null（存量资产不补算、不参与分组） */
export function normalizePhash(value: unknown): string | null {
  if (typeof value !== 'string') return null
  const v = value.trim().toLowerCase()
  return HEX16.test(v) ? v : null
}

/** 64bit dHash 汉明距离；输入必须都是 normalizePhash 认可的 16 位 hex */
export function hammingDistance(a: string, b: string): number {
  const x = normalizePhash(a)
  const y = normalizePhash(b)
  if (!x || !y) throw new Error('hammingDistance: 两个参数都必须是 16 位 hex')
  const ai = BigInt(`0x${x}`)
  const bi = BigInt(`0x${y}`)
  let bits = ai ^ bi
  let n = 0
  while (bits !== 0n) {
    bits &= bits - 1n
    n += 1
  }
  return n
}

function ts(value: string | null): number {
  if (!value) return 0
  const n = Date.parse(value)
  return Number.isFinite(n) ? n : 0
}

/**
 * 保留建议排序：收藏优先 → 字节数大者优先（通常质量更高）→ 拍摄时间新者优先
 * → 上传时间新者优先 → asset_id 字典序兜底。最终返回有序 asset_id 列表，
 * 第一项是系统最建议保留的一张；**建议不等于删除指令**。
 */
function adviceOrder(a: PhashAssetRow, b: PhashAssetRow): number {
  if (a.favorite !== b.favorite) return a.favorite ? -1 : 1
  if (a.bytes !== b.bytes) return b.bytes - a.bytes
  const ac = ts(a.captured_at)
  const bc = ts(b.captured_at)
  if (ac !== bc) return bc - ac
  const au = ts(a.created_at)
  const bu = ts(b.created_at)
  if (au !== bu) return bu - au
  return a.id.localeCompare(b.id)
}

/**
 * 确定性分组：把「汉明距离 ≤ threshold」的资产对做并查集连通分量，候选组就是
 * 连通分量。这样链式相似（A~B、B~C）会自然成组，且结果与输入顺序无关；组内
 * 最远距离可能大于 threshold，max_distance 会如实回显，绝不隐瞒。
 */
export function buildDuplicateGroups(rows: PhashAssetRow[], threshold = PHASH_CONFIG.threshold): DuplicateGroup[] {
  if (!Number.isInteger(threshold) || threshold < 0 || threshold > 64) {
    throw new Error('buildDuplicateGroups: threshold 必须是 0..64 的整数')
  }
  const clean = rows
    .map((r) => ({ ...r, perceptual_hash: normalizePhash(r.perceptual_hash) }))
    .filter((r): r is PhashAssetRow & { perceptual_hash: string } => r.perceptual_hash !== null)
    .sort((a, b) => a.id.localeCompare(b.id))

  const parent = clean.map((_, i) => i)
  const find = (i: number): number => {
    while (parent[i] !== i) {
      parent[i] = parent[parent[i]]
      i = parent[i]
    }
    return i
  }
  const union = (a: number, b: number): void => {
    const ra = find(a)
    const rb = find(b)
    if (ra !== rb) parent[rb] = ra
  }

  for (let i = 0; i < clean.length; i += 1) {
    for (let j = i + 1; j < clean.length; j += 1) {
      if (hammingDistance(clean[i].perceptual_hash, clean[j].perceptual_hash) <= threshold) union(i, j)
    }
  }

  const byRoot = new Map<number, Array<PhashAssetRow & { perceptual_hash: string }>>()
  clean.forEach((row, i) => {
    const root = find(i)
    const bucket = byRoot.get(root) || []
    bucket.push(row)
    byRoot.set(root, bucket)
  })
  const groups = [...byRoot.values()]

  return groups
    .filter((g) => g.length >= 2)
    .map((g) => {
      let maxDistance = 0
      for (let i = 0; i < g.length; i += 1) {
        for (let j = i + 1; j < g.length; j += 1) {
          maxDistance = Math.max(maxDistance, hammingDistance(g[i].perceptual_hash, g[j].perceptual_hash))
        }
      }
      const ids = g.map((r) => r.id).sort()
      const groupId = `dup_${createHash('sha256').update(ids.join(',')).digest('hex').slice(0, 16)}`
      const advised = [...g].sort(adviceOrder)
      const totalBytes = g.reduce((sum, r) => sum + Math.max(0, Number(r.bytes) || 0), 0)
      const keepBytes = Math.max(0, Number(advised[0].bytes) || 0)
      return {
        group_id: groupId,
        asset_ids: ids,
        max_distance: maxDistance,
        reason: 'perceptual_hash' as const,
        keep_advice: advised.map((r) => r.id),
        reclaimable_bytes: Math.max(0, totalBytes - keepBytes)
      }
    })
    .sort((a, b) => a.group_id.localeCompare(b.group_id))
}
