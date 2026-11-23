/**
 * embedding-client.ts — 后端唯一的检索出网口（调 ai-service POST /search/query）
 *
 * 三条纪律（照抄 asr-client.ts 的结构，参数按检索链路调整）：
 *   1. 只有这里能出网。供应商 SDK / 密钥 / 重试 / 熔断 / 计量全在 ai-service 里；
 *   2. 超时不重试（下游已排队，再发只会压得更深）；只有连接错误和 5xx 重试 1 次；
 *   3. household_id 只用于计量，模型不可见；request_id 仅用于跨服务对账日志。
 *
 * 超时层级：ai-service provider 2500ms < 本文件 3000ms < 语音守护 6000ms < 设备 6500ms。
 */
import { Injectable, Logger } from '@nestjs/common'
import { ApiError } from '../common/http'

export interface EmbeddingResult {
  vector: number[]
  provider: string
  ms: number
}

/* 熔断：30s 窗口内 5 次失败 → 打开 30s（与 ai-service gateway 同一组数字） */
const CIRCUIT_WINDOW_MS = 30_000
const CIRCUIT_FAIL_THRESHOLD = 5
const CIRCUIT_OPEN_MS = 30_000
const RETRY_DELAY_MS = 200
const MAX_ATTEMPTS = 2

@Injectable()
export class EmbeddingClient {
  private readonly logger = new Logger('search-client')
  private readonly failures: number[] = []
  private openedAt = 0

  private get baseUrl(): string {
    return (process.env.AI_SERVICE_URL || 'http://127.0.0.1:8100').replace(/\/+$/, '')
  }

  private get timeoutMs(): number {
    const v = Number(process.env.SEARCH_TIMEOUT_MS || 3000)
    return Number.isFinite(v) && v > 0 ? v : 3000
  }

  /**
   * 文本 → query 向量。
   * @throws ApiError 504 SEARCH_TIMEOUT / 502 SEARCH_UPSTREAM / 429 RATE_LIMITED
   */
  async embedQuery(text: string, householdId: string, requestId = ''): Promise<EmbeddingResult> {
    const started = Date.now()
    if (!this.allow()) {
      throw new ApiError(502, 'SEARCH_UPSTREAM', '检索服务暂时不可用，请稍后再试')
    }

    const payload = JSON.stringify({
      text,
      household_id: householdId,
      request_id: requestId || undefined,
      top_k: 9
    })

    for (let attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
      let res: Response
      try {
        res = await fetch(`${this.baseUrl}/search/query`, {
          method: 'POST',
          headers: { 'content-type': 'application/json' },
          body: payload,
          signal: AbortSignal.timeout(this.timeoutMs)
        })
      } catch (err) {
        if (isTimeout(err)) {
          this.recordFailure()
          this.logger.warn(`search_timeout request_id=${requestId} timeout_ms=${this.timeoutMs}`)
          throw new ApiError(504, 'SEARCH_TIMEOUT', '检索服务超时，请稍后再试')
        }
        this.recordFailure()
        this.logger.warn(`search_connect_fail request_id=${requestId} attempt=${attempt} err=${stringifyErr(err)}`)
        if (attempt >= MAX_ATTEMPTS) {
          throw new ApiError(502, 'SEARCH_UPSTREAM', '检索服务暂时不可用，请稍后再试')
        }
        await sleep(RETRY_DELAY_MS)
        continue
      }

      if (res.status === 429) {
        this.recordFailure()
        throw new ApiError(429, 'RATE_LIMITED', '检索调用过于频繁，请稍后再试')
      }

      if (res.status >= 500) {
        this.recordFailure()
        this.logger.warn(`search_upstream_5xx request_id=${requestId} status=${res.status} attempt=${attempt}`)
        if (attempt >= MAX_ATTEMPTS) {
          throw new ApiError(502, 'SEARCH_UPSTREAM', '检索服务暂时不可用，请稍后再试')
        }
        await sleep(RETRY_DELAY_MS)
        continue
      }

      if (!res.ok) {
        this.recordFailure()
        const detail = await res.text().catch(() => '')
        this.logger.error(`search_bad_request request_id=${requestId} status=${res.status} body=${detail.slice(0, 200)}`)
        throw new ApiError(502, 'SEARCH_UPSTREAM', '检索服务拒绝了这次请求')
      }

      const body = (await res.json().catch(() => null)) as any
      if (!body || !Array.isArray(body.vector) || body.vector.length === 0) {
        this.recordFailure()
        this.logger.error(`search_bad_body request_id=${requestId}`)
        throw new ApiError(502, 'SEARCH_UPSTREAM', '检索服务返回了无法解析的向量')
      }

      this.recordSuccess()
      return {
        vector: body.vector.map(Number),
        provider: typeof body.provider === 'string' && body.provider ? body.provider : 'unknown',
        ms: typeof body.ms === 'number' ? body.ms : Date.now() - started
      }
    }

    throw new ApiError(502, 'SEARCH_UPSTREAM', '检索服务暂时不可用，请稍后再试')
  }

  /* ---------------- 熔断（进程内，单实例） ---------------- */

  private allow(): boolean {
    const now = Date.now()
    if (this.openedAt === 0) return true
    if (now - this.openedAt < CIRCUIT_OPEN_MS) return false
    this.openedAt = 0
    this.failures.length = 0
    return true
  }

  private recordFailure(): void {
    const now = Date.now()
    this.failures.push(now)
    while (this.failures.length > 0 && now - this.failures[0] > CIRCUIT_WINDOW_MS) {
      this.failures.shift()
    }
    if (this.failures.length >= CIRCUIT_FAIL_THRESHOLD && this.openedAt === 0) {
      this.openedAt = now
      this.logger.error(`search_circuit_open failures=${this.failures.length} window_ms=${CIRCUIT_WINDOW_MS}`)
    }
  }

  private recordSuccess(): void {
    this.failures.length = 0
    this.openedAt = 0
  }
}

function isTimeout(err: unknown): boolean {
  const e = err as any
  return e?.name === 'TimeoutError' || e?.name === 'AbortError' || e?.code === 'ETIMEDOUT'
}

function stringifyErr(err: unknown): string {
  const e = err as any
  if (!e) return 'unknown'
  return `${e.name || 'Error'}:${e.message || ''}${e.cause?.code ? `(${e.cause.code})` : ''}`
}

function sleep(ms: number): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, ms))
}
