/**
 * asr-client.ts — 后端唯一的 ASR 出网口（调 ai-service）
 *
 * 三条纪律：
 *   1. **只有这里能出网**。供应商 SDK / 密钥 / 重试 / 熔断全在 ai-service 里，
 *      后端拿不到供应商凭据 —— 这也是 PRD P0-6「后端不得直连供应商」的落地方式。
 *   2. **失败要能分清「ASR 服务挂了」与「用户没说话」**：后者是 200 + 空文本，
 *      绝不会经过本文件的错误分支（见 voice.service.ts）。把两者混成一个 5xx，
 *      会让失败率告警把「用户清了清嗓子」算成服务故障。
 *   3. **超时不重试**。超时说明下游已经在排队，再发一次只会把队列压得更深；
 *      只有「连接错误」和「5xx」值得重试一次 —— 前者是本机与 ai-service 之间的
 *      瞬时抖动（容器刚起、端口刚绑），后者是上游偶发。
 *
 * 与 ai-service 内部 gateway 的分工：那边还有一层「供应商主备 + 熔断 + 计量」，
 * 单次 2500ms；这边是**整条 ASR 阶段**的 3000ms（设计 §2.10b）。两层超时不是重复：
 * 外层保证设备在 6.5s 预算内一定拿到结论，内层保证供应商超时不会拖垮 ai-service。
 */
import { Injectable, Logger } from '@nestjs/common'
import { ApiError } from '../common/http'

export interface AsrTranscribeResult {
  text: string
  confidence: number
  provider: string
  ms: number
}

/** mock 模式的默认文本：与设计文档 §2.10a 的示例同一句，便于对账日志 */
const MOCK_DEFAULT_TEXT = '找一下去年在海边拍的照片'

/* 熔断：30s 窗口内 5 次失败 → 打开 30s（与 ai-service gateway 同一组数字） */
const CIRCUIT_WINDOW_MS = 30_000
const CIRCUIT_FAIL_THRESHOLD = 5
const CIRCUIT_OPEN_MS = 30_000
/** 重试前的退避：只给瞬时抖动一点时间，不给「服务真的挂了」增加排队 */
const RETRY_DELAY_MS = 200
const MAX_ATTEMPTS = 2

@Injectable()
export class AsrClient {
  private readonly logger = new Logger('asr')
  /** 最近一次窗口内的失败时刻（毫秒），只在打开判定时用 */
  private readonly failures: number[] = []
  /** 熔断打开时刻；0 = 关闭 */
  private openedAt = 0

  /** `mock` = 进程内桩（默认）；`http` = 真调 ai-service。生产必须 http */
  private get mode(): 'mock' | 'http' {
    return String(process.env.ASR_MODE || 'mock').toLowerCase() === 'http' ? 'http' : 'mock'
  }

  private get timeoutMs(): number {
    const v = Number(process.env.ASR_TIMEOUT_MS || 3000)
    return Number.isFinite(v) && v > 0 ? v : 3000
  }

  private get baseUrl(): string {
    return (process.env.AI_SERVICE_URL || 'http://127.0.0.1:8100').replace(/\/+$/, '')
  }

  /** 当前是否处于 mock 模式（controller 用它决定要不要接受 X-Mock-Transcript 头） */
  isMock(): boolean {
    return this.mode === 'mock'
  }

  /**
   * 把一段 WAV 变成文本。
   *
   * @param mockText 仅 mock 模式生效；`''`（空串）是**合法输入**，表示「用户没说话」，
   *                 因此用 `undefined` 表示「不覆盖」，不能用 `||` 兜底。
   * @throws ApiError 504 ASR_TIMEOUT（超时，不重试）/ 502 ASR_UPSTREAM（上游挂/熔断）/ 429 RATE_LIMITED
   */
  async transcribe(
    wav: Buffer,
    householdId: string,
    requestId: string,
    mockText?: string
  ): Promise<AsrTranscribeResult> {
    const started = Date.now()

    if (this.mode === 'mock') {
      const text = mockText === undefined ? MOCK_DEFAULT_TEXT : mockText
      return {
        text,
        // 空文本给 0 置信度：让「空但置信度 0.95」这种自相矛盾的组合在日志里直接可见
        confidence: text.length > 0 ? 0.95 : 0,
        provider: 'mock',
        ms: Date.now() - started
      }
    }

    if (!this.allow()) {
      throw new ApiError(502, 'ASR_UPSTREAM', '语音识别服务暂时不可用，请稍后再试')
    }

    const payload = JSON.stringify({
      audio_b64: wav.toString('base64'),
      sample_rate: 16000,
      format: 'wav',
      language: 'zh',
      household_id: householdId,
      request_id: requestId
    })

    for (let attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
      let res: Response
      try {
        res = await fetch(`${this.baseUrl}/asr/transcribe`, {
          method: 'POST',
          headers: { 'content-type': 'application/json' },
          body: payload,
          signal: AbortSignal.timeout(this.timeoutMs)
        })
      } catch (err) {
        /* 超时与「连不上」必须分开处理：超时不重试（下游已在排队），连接错误重试一次 */
        if (isTimeout(err)) {
          this.recordFailure()
          this.logger.warn(`asr_timeout request_id=${requestId} timeout_ms=${this.timeoutMs}`)
          throw new ApiError(504, 'ASR_TIMEOUT', '语音识别超时，请再说一次')
        }
        this.recordFailure()
        this.logger.warn(`asr_connect_fail request_id=${requestId} attempt=${attempt} err=${stringifyErr(err)}`)
        if (attempt >= MAX_ATTEMPTS) {
          throw new ApiError(502, 'ASR_UPSTREAM', '语音识别服务暂时不可用，请稍后再试')
        }
        await sleep(RETRY_DELAY_MS)
        continue
      }

      if (res.status === 429) {
        /* 户级频率/预算熔断：不是故障，是「这个户用太多了」，原样透传成 429 */
        this.recordFailure()
        throw new ApiError(429, 'RATE_LIMITED', '语音识别调用过于频繁，请稍后再试')
      }

      if (res.status >= 500) {
        this.recordFailure()
        this.logger.warn(`asr_upstream_5xx request_id=${requestId} status=${res.status} attempt=${attempt}`)
        if (attempt >= MAX_ATTEMPTS) {
          throw new ApiError(502, 'ASR_UPSTREAM', '语音识别服务暂时不可用，请稍后再试')
        }
        await sleep(RETRY_DELAY_MS)
        continue
      }

      if (!res.ok) {
        /* 4xx：我们的请求形状不对（或 ai-service 判定音频非法）。重试无意义 ——
         * 同样的字节发两次，得到的还是同一个 4xx，只是多花一次往返 */
        this.recordFailure()
        const detail = await res.text().catch(() => '')
        this.logger.error(`asr_bad_request request_id=${requestId} status=${res.status} body=${detail.slice(0, 200)}`)
        throw new ApiError(502, 'ASR_UPSTREAM', '语音识别服务拒绝了这次请求')
      }

      const body = (await res.json().catch(() => null)) as any
      if (!body || typeof body.text !== 'string') {
        this.recordFailure()
        this.logger.error(`asr_bad_body request_id=${requestId}`)
        throw new ApiError(502, 'ASR_UPSTREAM', '语音识别服务返回了无法解析的结果')
      }

      this.recordSuccess()
      return {
        text: body.text,
        // 缺失时给 0.5（既不是「确信为空」也不是「确信正确」），避免 NaN 进 JSON
        confidence: typeof body.confidence === 'number' ? body.confidence : 0.5,
        provider: typeof body.provider === 'string' && body.provider ? body.provider : 'unknown',
        ms: typeof body.ms === 'number' ? body.ms : Date.now() - started
      }
    }

    /* 循环只有两条出口会走到这里之外的路径；兜底仍要抛，不能返回 undefined */
    throw new ApiError(502, 'ASR_UPSTREAM', '语音识别服务暂时不可用，请稍后再试')
  }

  /* ---------------- 熔断（进程内，单实例） ---------------- */

  private allow(): boolean {
    const now = Date.now()
    if (this.openedAt === 0) return true
    if (now - this.openedAt < CIRCUIT_OPEN_MS) return false
    /* 半开：放一个请求过去试探。成功则关闭，失败会再次打开 */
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
      this.logger.error(`asr_circuit_open failures=${this.failures.length} window_ms=${CIRCUIT_WINDOW_MS}`)
    }
  }

  private recordSuccess(): void {
    this.failures.length = 0
    this.openedAt = 0
  }
}

/**
 * 区分「超时」与其它网络错误。
 *
 * Node 的 `AbortSignal.timeout()` 在 fetch 内部抛 `DOMException: TimeoutError`；
 * 连接被拒 / DNS 失败抛 `TypeError: fetch failed`（cause 里带 ECONNREFUSED）。
 * 两者处理策略完全相反（超时不重试、连接错误重试），所以必须显式分开，
 * 不能统一 catch 一下了事。
 */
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
