/**
 * search.types.ts — 检索内核的共享常量与类型（唯一真相）
 *
 * 任何文件都不得再自行定义 engine / degraded_from 的字符串字面量。
 * `resolveSearchConfig()` 在 SearchService 构造阶段调用：配置矛盾 → throw →
 * Nest DI 失败 → 进程启动失败（P0-4「配置错误启动即失败」）。
 *
 * 模式分派表（架构 §1.3，唯一真相）：
 *   mock  + mock-lexical/stub-recent → 后端词面匹配（stub-recent 仅旧别名，打 WARN）
 *   mock  + hybrid                  → 启动失败
 *   real  + hybrid                  → query 向量 → 后端余弦
 *   real  + 其它/缺省               → 启动失败
 */
export const ENGINE = {
  MOCK_LEXICAL: 'mock-lexical',
  HYBRID: 'hybrid',
  KEYWORD_FALLBACK: 'keyword_fallback',
  RECENT_FALLBACK: 'recent_fallback'
} as const
export type Engine = (typeof ENGINE)[keyof typeof ENGINE]

/** 降级来源只有两种：null（正常/真无匹配）与 'hybrid'（从 hybrid 降级） */
export const DEGRADED_FROM = {
  NONE: null,
  HYBRID: 'hybrid'
} as const
export type DegradedFrom = (typeof DEGRADED_FROM)[keyof typeof DEGRADED_FROM]

/** 固件载荷 count ≤ 9；入口仍校验 1..10（向后兼容） */
export const MAX_EFFECTIVE_TOP_K = 9
export const DEFAULT_TOP_K = 5

/** 「谁问的」。小程序 = userId；相框 = deviceId。两者互斥但都必须落进 turns。 */
export interface SearchOrigin {
  userId?: string | null
  deviceId?: string | null
}

export interface SearchHit {
  asset_id: string
  score: number
  low_confidence: boolean
  thumb_url: string
  /** V1.6：拍摄时间缺失为 null，绝不用上传时间兜底 */
  capture_time: string | null
  /** V1.6：粗地名；无地点为空串 */
  place_name: string
}

export interface SearchParsed {
  top_k?: number
  time_range?: [string, string]
  place?: string
}

export interface SearchResult {
  /** 契约只允许 matched / not_found，降级不新增枚举 */
  status: 'matched' | 'not_found'
  items: SearchHit[]
  engine: Engine
  degraded_from: DegradedFrom
  /** 查询解析结果（top_k / time_range / place），由 Conversation 原样透传 */
  parsed?: SearchParsed
}

export interface SearchConfig {
  index_mode: 'mock' | 'real'
  search_engine: Engine
  /** 内核 topK 上限（恒 9） */
  effective_top_k: number
  /** 后端不直连向量供应商，仅用于配置展示与自检 */
  embed_dim: number
}

function normalizeMode(raw: string | undefined, fallback: string): string {
  return String(raw || fallback).trim().toLowerCase()
}

/**
 * 启动自检：非法组合直接抛错，绝不静默跑桩。
 * 供应商名拼错时同样失败 —— 「生产在跑 mock 而日志看不出来」是最贵的故障。
 */
export function resolveSearchConfig(env: NodeJS.ProcessEnv = process.env): SearchConfig {
  const indexMode = normalizeMode(env.INDEX_MODE, 'mock')
  if (indexMode !== 'mock' && indexMode !== 'real') {
    throw new Error(`[search] 非法 INDEX_MODE=${indexMode}，只接受 mock | real`)
  }

  let engineRaw = normalizeMode(env.SEARCH_ENGINE, ENGINE.MOCK_LEXICAL)
  if (engineRaw === 'stub-recent') {
    // 旧别名只接受、打 WARN，绝不出现在响应里（架构 §〇.5）
    console.warn('[search] SEARCH_ENGINE=stub-recent 是旧别名，按 mock-lexical 处理')
    engineRaw = ENGINE.MOCK_LEXICAL
  }

  const known = new Set<string>(Object.values(ENGINE))
  if (!known.has(engineRaw)) {
    throw new Error(`[search] 非法 SEARCH_ENGINE=${engineRaw}，只接受 ${Array.from(known).join(' | ')}`)
  }

  if (indexMode === 'mock' && engineRaw === ENGINE.HYBRID) {
    throw new Error('[search] 配置矛盾：INDEX_MODE=mock 不能配 SEARCH_ENGINE=hybrid')
  }
  if (indexMode === 'real' && engineRaw !== ENGINE.HYBRID) {
    throw new Error('[search] 配置矛盾：INDEX_MODE=real 必须配 SEARCH_ENGINE=hybrid')
  }

  const rawDim = Number(env.EMBED_DIM || 512)
  const embedDim = Number.isFinite(rawDim) && rawDim > 0 ? Math.floor(rawDim) : 512

  return {
    index_mode: indexMode,
    search_engine: engineRaw as Engine,
    effective_top_k: MAX_EFFECTIVE_TOP_K,
    embed_dim: embedDim
  }
}
