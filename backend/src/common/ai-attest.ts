/**
 * ai-attest.ts — 启动期「跨服务供应商一致性」自检
 *
 * 解决的问题：后端把 `ASR_MODE=http` / `INDEX_MODE=real` 配好了，**不代表** ai-service
 * 那边真的接了供应商。ai-service 自己的 `ASR_PROVIDER` / `SEARCH_PROVIDER` / `VLM_PROVIDER`
 * 默认全是 `mock`，而它只在自己启动日志里打一行 warning —— 于是整条链路「看起来是 real」，
 * 实际识别结果永远是那句默认文本、向量永远是 sha256 分槽哈希。
 *
 * 这正是 P0-5 的另一半：只堵后端的 mock 不够，必须问一句「你现在到底用哪个供应商」。
 * ai-service 的 `/healthz` 从第一版起就带 `provider` / `search_provider` / `caption_provider`，
 * 这里直接消费它，不需要新接口。
 *
 * 判定策略（刻意不对称）：
 *   - **供应商是 mock** → 生产环境拒绝启动。这是「静默撒谎」，业务指标上不可见；
 *   - **服务不可达** → 只打 ERROR 不拦启动。降级是诚实的（检索会走 recent_fallback
 *     并在响应里标 `degraded_from=hybrid`），而且「依赖没起来就不让主服务起来」会让
 *     容器编排陷入互相等待。可达时的 mismatch 才是必须拦的那一类。
 */
import { Logger } from '@nestjs/common'
import { providerModes } from './config'

export interface AiAttestation {
  checked_at: string
  reachable: boolean
  base_url: string
  /** 本次自检「期望」的供应商（null = 该能力未启用，不检查） */
  expected: { asr: string | null; index: string | null; caption: string | null }
  /** ai-service 自报的实际供应商（不可达时全为 null） */
  actual: { asr: string | null; index: string | null; caption: string | null }
  /** 结构化问题码：UNREACHABLE / PROVIDER_MISMATCH:asr 之类，便于日志检索与测试断言 */
  problems: string[]
}

const REAL_PROVIDER = 'openai_compat'
const DEFAULT_TIMEOUT_MS = 2500

/**
 * 启动期缓存。`/healthz` 直接回这一份 —— 让「这台机器现在到底在跑什么」可以一条 curl 问清，
 * 而不是去翻启动日志（那种日志只在重启时出现一次，出事时早被刷掉了）。
 */
let cached: AiAttestation | null = null

export function lastAttestation(): AiAttestation | null {
  return cached
}

export function resetAttestationForTest(): void {
  cached = null
}

/**
 * 探一次 ai-service。永不抛错：所有失败都表达成 `reachable=false` + `problems`，
 * 由调用方决定是拦启动还是只记日志。
 */
export async function attestAiService(
  env: NodeJS.ProcessEnv = process.env,
  timeoutMs = DEFAULT_TIMEOUT_MS
): Promise<AiAttestation> {
  const modes = providerModes(env)
  const labelEnabled = String(env.LABEL_ENABLED || 'false').trim().toLowerCase() === 'true'
  const baseUrl = String(env.AI_SERVICE_URL || 'http://127.0.0.1:8100').replace(/\/+$/, '')

  const expected = {
    asr: modes.asr === 'http' ? REAL_PROVIDER : null,
    index: modes.index === 'real' ? REAL_PROVIDER : null,
    caption: labelEnabled ? REAL_PROVIDER : null
  }

  const result: AiAttestation = {
    checked_at: new Date().toISOString(),
    reachable: false,
    base_url: baseUrl,
    expected,
    actual: { asr: null, index: null, caption: null },
    problems: []
  }

  let body: any
  try {
    const res = await fetch(`${baseUrl}/healthz`, { signal: AbortSignal.timeout(timeoutMs) })
    if (!res.ok) {
      result.problems.push(`UNREACHABLE:ai-service /healthz 返回 ${res.status}`)
      cached = result
      return result
    }
    body = await res.json().catch(() => null)
  } catch (err) {
    result.problems.push(`UNREACHABLE:${(err as Error)?.message || String(err)}`)
    cached = result
    return result
  }

  if (!body || body.ok !== true) {
    result.problems.push('UNREACHABLE:/healthz 响应无法解析')
    cached = result
    return result
  }

  result.reachable = true
  result.actual = {
    asr: typeof body.provider === 'string' ? body.provider : null,
    index: typeof body.search_provider === 'string' ? body.search_provider : null,
    caption: typeof body.caption_provider === 'string' ? body.caption_provider : null
  }

  for (const key of ['asr', 'index', 'caption'] as const) {
    const want = expected[key]
    if (!want) continue
    if (result.actual[key] !== want) {
      result.problems.push(`PROVIDER_MISMATCH:${key}=${result.actual[key] ?? 'unknown'} (期望 ${want})`)
    }
  }

  cached = result
  return result
}

/** 把自检结果打成人类可读的日志（启动时调用一次，不重复刷屏） */
export function logAttestation(att: AiAttestation, logger: Logger): void {
  if (!att.reachable) {
    logger.error(
      `ai_attest_unreachable url=${att.base_url} —— 语音/语义检索会全部降级；` +
        `ai-service 起好后无需重启本服务，首个请求会自动恢复`
    )
    return
  }
  const mismatch = att.problems.filter((p) => p.startsWith('PROVIDER_MISMATCH'))
  if (mismatch.length === 0) {
    logger.log(
      `ai_attest_ok asr=${att.actual.asr ?? '-'} index=${att.actual.index ?? '-'} caption=${att.actual.caption ?? '-'}`
    )
    return
  }
  /* 这条日志是全项目最该被看见的：它意味着「配置说是 real，实际在跑桩」 */
  logger.error(`ai_attest_mismatch ${mismatch.join(' | ')}  ← ai-service 仍是 mock 供应商`)
}
