/**
 * rate-limit.ts — 进程内固定窗口计数器
 *
 * 为什么不用 Redis：本期是单进程 pglite 部署，多一个外部依赖换不来更强的保证。
 * 为什么用固定窗口而不是滑动日志：这里防的是「6 位码穷举」，窗口边界最多带来 2 倍
 * 误差，而每条记录只存 {count, resetAt} 两个数，几千个 IP 也不涨内存。
 *
 * 语义刻意是「先占位、成功再退还」，而不是「失败后记账」：
 *   占位在入口 → 并发洪水里所有请求都已扣掉额度，不会出现「100 个请求同时通过检查、
 *   然后一起失败」的窗口；
 *   成功退还 → 正常配对不消耗额度，用户手滑一次也不会把自己挤进黑名单。
 */

export interface TakeResult {
  allowed: boolean
  /** 被拒时建议等待的秒数，直接用于 Retry-After */
  retryAfterS: number
}

export class FixedWindowLimiter {
  private readonly buckets = new Map<string, { count: number; resetAt: number }>()

  /**
   * @param limit    窗口内允许的动作次数
   * @param windowMs 窗口长度
   * @param maxKeys  桶数量上限。键来自客户端（IP），不设上限就是一条内存耗尽的路径
   */
  constructor(
    private readonly limit: number,
    private readonly windowMs: number,
    private readonly maxKeys = 4096
  ) {}

  take(key: string, now: number = Date.now()): TakeResult {
    const b = this.buckets.get(key)
    if (!b || now >= b.resetAt) {
      this.sweep(now)
      this.buckets.set(key, { count: 1, resetAt: now + this.windowMs })
      return { allowed: true, retryAfterS: 0 }
    }
    if (b.count >= this.limit) {
      return { allowed: false, retryAfterS: Math.max(1, Math.ceil((b.resetAt - now) / 1000)) }
    }
    b.count++
    return { allowed: true, retryAfterS: 0 }
  }

  /** 退还一次占位（成功路径 / 服务端自身故障）。空桶直接删掉，别留垃圾 */
  refund(key: string): void {
    const b = this.buckets.get(key)
    if (!b) return
    b.count--
    if (b.count <= 0) this.buckets.delete(key)
  }

  reset(): void {
    this.buckets.clear()
  }

  /**
   * 只读快照（不占位、不退还）。用于限流告警里写「窗口内已经用掉几次额度」——
   * 没有它，运维看到一条 429 只知道"被挡了"，不知道"离解封还差几秒、之前错了几次"。
   * 桶不存在（从未请求 / 窗口已过）时返回 count=0、resetAt=0。
   */
  peek(key: string, now: number = Date.now()): { count: number; limit: number; resetInS: number } {
    const b = this.buckets.get(key)
    if (!b || now >= b.resetAt) return { count: 0, limit: this.limit, resetInS: 0 }
    return { count: b.count, limit: this.limit, resetInS: Math.max(1, Math.ceil((b.resetAt - now) / 1000)) }
  }

  get size(): number {
    return this.buckets.size
  }

  /** 满了先清过期桶；还满就按插入顺序丢最旧的，杜绝「伪造 IP 把内存撑爆」 */
  private sweep(now: number): void {
    if (this.buckets.size < this.maxKeys) return
    for (const [k, v] of this.buckets) {
      if (now >= v.resetAt) this.buckets.delete(k)
    }
    while (this.buckets.size >= this.maxKeys) {
      const oldest = this.buckets.keys().next()
      if (oldest.done) break
      this.buckets.delete(oldest.value)
    }
  }
}
