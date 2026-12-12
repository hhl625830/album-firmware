/**
 * place-index.policy.ts — 地点索引策略的**唯一 resolver**（架构 §3.1 禁令）
 *
 * 任何其它模块**不得**直查 `households.place_index_enabled`：
 *   `grep -rn "place_index_enabled" backend/src` 只允许命中 `src/privacy/`。
 * 这样如果将来真要做 device 级授权（PRD 明确本期不要），只换这一个 resolver 的
 * WHERE 条件，8 个调用点一行都不用动。
 *
 * 语义（写死）：
 *   - `households` 缺行 → **enabled=true, epoch=0**（默认开放，兼容还没建户的边界）。
 *   - `enabled=false` 时 epoch 只会更大；关闭动作 = 置关 + 清空 + epoch+1，同事务。
 *   - `client_epoch` 是客户端从 `GET /v1/households/privacy` 拿到的水位。
 *     `null`（老客户端没有这个字段）→ 只看 enabled；非 null 且不相等 → 写入闸丢弃 place。
 *
 * 纯函数式：只查一行，不改状态，可用任意 QueryFn（Db.query / 事务里的 q）调用。
 */
import type { QueryFn } from '../common/db'

export interface IndexPolicy {
  enabled: boolean
  epoch: number
}

/**
 * 判定地点索引是否可写/可读。
 *
 * 注意返回值**只有** enabled/epoch：updated_at / cleared_at 属于审计信息，
 * 只有 `GET /privacy` 需要，走 PrivacyService.get()，不在这个热路径里取。
 */
export async function resolveIndexPolicy(q: QueryFn, householdId: string): Promise<IndexPolicy> {
  const rows = await q<{ place_index_enabled: boolean | null; place_index_epoch: string | number | null }>(
    `SELECT place_index_enabled, place_index_epoch FROM households WHERE id = $1`,
    [householdId]
  )
  const row = rows[0]
  if (!row) return { enabled: true, epoch: 0 }
  return {
    // 缺行/老数据的 NULL 一律按"开启"处理（单向否决：只有明确的 false 才关）
    enabled: row.place_index_enabled !== false,
    epoch: Number(row.place_index_epoch || 0)
  }
}

/**
 * 写入闸判据：`enabled` 且（老客户端没带水位 / 水位与当前一致）。
 *
 * 客户端带的水位比服务端**更新**（例如用户刚在另一台手机打开）也不放行 ——
 * 宁可丢掉一次地名，也不能让旧客户端覆写用户刚关掉的隐私状态。
 */
export function placeWritable(policy: IndexPolicy, clientEpoch: number | null): boolean {
  if (!policy.enabled) return false
  if (clientEpoch === null || clientEpoch === undefined) return true
  return Number(clientEpoch) === policy.epoch
}
