/**
 * label.types.ts — VLM 自动打标的类型与配置契约
 *
 * `source` 与 `label_source` 的分工（设计 §0.1，唯一真相）：
 *   - asset_index.source       写入通道，恒为 seed | demo-vocab | pipeline，**不加 vlm**；
 *   - asset_index.label_source 文字作者，auto | vlm | user | manual，覆盖判定只看这一列。
 * user / manual 是锁定态，机器（VLM / 存量脚本 / 重试）一律不覆盖。
 *
 * resolveLabelConfig() 在模块装配期调用：任何非法值都 throw 让 Nest DI 失败、进程退出，
 * 而不是「悄悄用一个默认值继续跑」——拼错配置却静默跑桩是本期明令禁止的行为。
 */

/** 任务状态机：queued → processing → succeeded | failed */
export type LabelStatus = 'queued' | 'processing' | 'succeeded' | 'failed'

/** 文字作者。auto/vlm 可写；user/manual 锁定。 */
export type LabelSource = 'auto' | 'vlm' | 'user' | 'manual'

/** ai-service /caption 的成功响应（后端只保留这些字段，不镜像图片与户号） */
export interface CaptionResult {
  caption: string
  tags: string[]
  provider: string
  ms: number
}

/** 启动期解析出的不可变配置快照 */
export interface LabelConfig {
  enabled: boolean
  scan_ms: number
  max_attempts: number
  caption_timeout_ms: number
  ai_service_url: string
  index_mode: 'mock' | 'real'
}

/** label_jobs 的一行（与迁移表结构逐字段对应） */
export interface LabelJob {
  id: string
  asset_id: string
  household_id: string
  status: LabelStatus
  attempts: number
  max_attempts: number
  next_run_at: Date | string
  last_error_code: string | null
  skipped_reason: string | null
  created_at: Date | string
  updated_at: Date | string
  /** claim JOIN 出来的 L0 对象键与尺寸（仅 L0，绝不含 L1/L2/原图） */
  l0_key?: string | null
  l0_w?: number | null
  l0_h?: number | null
  label_source?: LabelSource | null
}

/** GET /v1/assets/:assetId/label-job 的返回体：无任何文字字段 */
export interface LabelStatusView {
  asset_id: string
  status: LabelStatus
  attempts: number
  max_attempts: number
  last_error_code: string | null
  skipped_reason: string | null
  next_run_at: string
  updated_at: string
}

const DEFAULT_SCAN_MS = 5000
const DEFAULT_MAX_ATTEMPTS = 3
const DEFAULT_CAPTION_TIMEOUT_MS = 10000
const DEFAULT_AI_SERVICE_URL = 'http://127.0.0.1:8100'

function positiveInt(raw: string | undefined, fallback: number, name: string): number {
  if (raw === undefined || raw === '') return fallback
  const value = Number(raw)
  if (!Number.isInteger(value) || value <= 0) {
    throw new Error(`${name} 必须是正整数，收到：${raw}`)
  }
  return value
}

/**
 * 从环境变量解析一次配置。非法值直接抛错（启动即失败）。
 *
 * LABEL_ENABLED 默认 false：既有 mock e2e 不该被后台 worker 干扰时序；
 * 打标验收与生产需显式设为 true。mock / real 的语义差异见设计 §0.3：
 * mock 档回写严格不碰 embedding / index_status；real 档同事务清向量并入队。
 */
export function resolveLabelConfig(env: NodeJS.ProcessEnv = process.env): LabelConfig {
  const indexModeRaw = String(env.INDEX_MODE || 'mock').trim().toLowerCase()
  if (indexModeRaw !== 'mock' && indexModeRaw !== 'real') {
    throw new Error(`INDEX_MODE 只能是 mock | real，收到：${indexModeRaw}`)
  }

  const scanMs = positiveInt(env.LABEL_SCAN_MS, DEFAULT_SCAN_MS, 'LABEL_SCAN_MS')
  const maxAttempts = positiveInt(env.LABEL_MAX_ATTEMPTS, DEFAULT_MAX_ATTEMPTS, 'LABEL_MAX_ATTEMPTS')
  const captionTimeoutMs = positiveInt(
    env.CAPTION_TIMEOUT_MS,
    DEFAULT_CAPTION_TIMEOUT_MS,
    'CAPTION_TIMEOUT_MS'
  )

  // 部署约定（不在代码里强制）：CAPTION_TIMEOUT_MS 默认 10000 > ai-service 内层
  // VLM_TIMEOUT_MS 默认 8000，外层永远晚于内层放弃，才能拿到有语义的错误码做退避。
  // 这里只校验「是正整数」——测试可以故意调小以快速覆盖超时分支。

  const aiServiceUrl = String(env.AI_SERVICE_URL || DEFAULT_AI_SERVICE_URL).trim().replace(/\/$/, '')
  if (!aiServiceUrl) throw new Error('AI_SERVICE_URL 不能为空')

  return {
    enabled: String(env.LABEL_ENABLED || 'false').trim().toLowerCase() === 'true',
    scan_ms: scanMs,
    max_attempts: maxAttempts,
    caption_timeout_ms: captionTimeoutMs,
    ai_service_url: aiServiceUrl,
    index_mode: indexModeRaw as 'mock' | 'real'
  }
}
