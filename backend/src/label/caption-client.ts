/**
 * caption-client.ts — 后端唯一调用 ai-service `POST /caption` 的出口
 *
 * 纪律：
 *   - 外层超时（CAPTION_TIMEOUT_MS）> ai-service 内层 VLM_TIMEOUT_MS，内层先放弃；
 *   - 超时不重试（下游已排队，再发只会压得更深）；5xx / 网络错误重试 1 次；
 *   - 429 → CAPTION_RATE_LIMITED，其它 4xx 不重试；
 *   - 进程内熔断（5 次 / 30s 窗口 / 30s 打开），打开期快速失败；
 *   - **不打任何日志**：caption / tags / 图片 hash 都是隐私，由 worker 只记计数与错误码。
 *
 * 响应字段类型在此校验：模型偶尔会返回 tags 非数组，转成 INVALID_VLM_OUTPUT
 * 让任务按「输出非法」失败，而不是写进 search_text 污染检索。
 */
import { Injectable } from '@nestjs/common'
import { ApiError } from '../common/http'
import { CaptionResult, resolveLabelConfig } from './label.types'

interface CircuitState {
  failures: number[]
  openedAt: number
  halfOpen: boolean
}

const CIRCUIT_FAIL_THRESHOLD = 5
const CIRCUIT_WINDOW_MS = 30_000
const CIRCUIT_OPEN_MS = 30_000
const RETRY_DELAY_MS = 200

@Injectable()
export class CaptionClient {
  private readonly baseUrl: string
  private readonly timeoutMs: number
  private readonly breaker: CircuitState = { failures: [], openedAt: 0, halfOpen: false }

  constructor() {
    const cfg = resolveLabelConfig()
    this.baseUrl = cfg.ai_service_url
    this.timeoutMs = cfg.caption_timeout_ms
  }

  async caption(imageBytes: Buffer, householdId: string, requestId: string): Promise<CaptionResult> {
    if (!this.allow()) throw new ApiError(502, 'CAPTION_UPSTREAM', '视觉描述服务熔断中')

    const body = JSON.stringify({
      image_b64: imageBytes.toString('base64'),
      household_id: householdId,
      request_id: requestId
    })

    let lastStatus = 0
    for (let attempt = 0; attempt < 2; attempt++) {
      try {
        const res = await fetch(`${this.baseUrl}/caption`, {
          method: 'POST',
          headers: { 'content-type': 'application/json' },
          body,
          signal: AbortSignal.timeout(this.timeoutMs)
        })
        lastStatus = res.status
        if (res.status === 429) {
          this.recordFailure()
          throw new ApiError(429, 'CAPTION_RATE_LIMITED', '视觉描述服务限流')
        }
        if (res.status === 504) {
          this.recordFailure()
          throw new ApiError(504, 'CAPTION_TIMEOUT', '视觉描述上游超时')
        }
        if (res.status >= 500) {
          this.recordFailure()
          if (attempt === 0) {
            await this.delay(RETRY_DELAY_MS)
            continue
          }
          throw new ApiError(502, 'CAPTION_UPSTREAM', '视觉描述服务不可用')
        }
        if (res.status >= 400) {
          this.recordFailure()
          throw new ApiError(502, 'CAPTION_UPSTREAM', '视觉描述服务拒绝了请求')
        }

        const payload: unknown = await res.json()
        this.recordSuccess()
        return this.normalize(payload)
      } catch (err) {
        if (err instanceof ApiError) throw err
        const name = (err as Error)?.name || ''
        const isTimeout = name === 'TimeoutError' || name === 'AbortError'
        this.recordFailure()
        if (isTimeout) {
          // 超时不重试、不换目标：外层已经比内层晚放弃，重试只会放大拥塞。
          throw new ApiError(504, 'CAPTION_TIMEOUT', '视觉描述请求超时')
        }
        if (attempt === 0) {
          await this.delay(RETRY_DELAY_MS)
          continue
        }
        throw new ApiError(502, 'CAPTION_UPSTREAM', `视觉描述连接失败（${lastStatus || 'network'}）`)
      }
    }
    throw new ApiError(502, 'CAPTION_UPSTREAM', '视觉描述服务不可用')
  }

  /** 熔断放行判定。半开态放行一次试探，结果由 recordSuccess/recordFailure 决定。 */
  private allow(): boolean {
    const now = Date.now()
    if (this.breaker.openedAt === 0) return true
    if (now - this.breaker.openedAt < CIRCUIT_OPEN_MS) return false
    this.breaker.halfOpen = true
    this.breaker.openedAt = now
    return true
  }

  private recordFailure(): void {
    const now = Date.now()
    if (this.breaker.halfOpen) {
      this.breaker.openedAt = now
      this.breaker.halfOpen = false
      return
    }
    this.breaker.failures.push(now)
    const cutoff = now - CIRCUIT_WINDOW_MS
    while (this.breaker.failures.length && this.breaker.failures[0] <= cutoff) {
      this.breaker.failures.shift()
    }
    if (this.breaker.failures.length >= CIRCUIT_FAIL_THRESHOLD && !this.breaker.halfOpen) {
      this.breaker.openedAt = now
    }
  }

  private recordSuccess(): void {
    this.breaker.failures = []
    this.breaker.openedAt = 0
    this.breaker.halfOpen = false
  }

  private delay(ms: number): Promise<void> {
    return new Promise((resolve) => setTimeout(resolve, ms))
  }

  /** 归一化响应：任何字段形状不对都判 INVALID_VLM_OUTPUT（不写库、只记错误码）。 */
  private normalize(payload: unknown): CaptionResult {
    const p = payload as Record<string, unknown> | null
    if (!p || typeof p !== 'object') {
      throw new ApiError(502, 'INVALID_VLM_OUTPUT', '视觉描述响应格式不正确')
    }
    if (typeof p.caption !== 'string' || !Array.isArray(p.tags)) {
      throw new ApiError(502, 'INVALID_VLM_OUTPUT', '视觉描述响应格式不正确')
    }
    for (const tag of p.tags) {
      if (typeof tag !== 'string') {
        throw new ApiError(502, 'INVALID_VLM_OUTPUT', '视觉描述响应格式不正确')
      }
    }
    return {
      caption: p.caption,
      tags: p.tags as string[],
      provider: typeof p.provider === 'string' ? p.provider : 'unknown',
      ms: typeof p.ms === 'number' && Number.isFinite(p.ms) ? p.ms : 0
    }
  }
}
