/**
 * search.service.ts — 统一检索内核（两条入口共用的唯一实现）
 *
 * 职责边界：
 *   - mock：读 asset_index.search_text（无行则用 demoTextFor 兜底），进程内词面匹配，不调 ai-service；
 *   - real：调 ai-service 取 query 向量 → 余弦与 BM25 双路排名 → RRF 融合；
 *   - 降级全部在 backend 这一层完成：上游故障 → recent_fallback；召回不足 → keyword_fallback；
 *   - **白名单二次校验唯一落点** = toHits()：先按 household 重取 id/layers，再 presignGet。
 *     ai-service 返回值、客户端字段、caption 注入文本都不得决定 asset_id 或 thumb_url。
 *
 * 契约不变：{status: matched|not_found, items, engine, degraded_from: null|hybrid}。
 * 构造阶段调 resolveSearchConfig() 做启动自检（配置矛盾 → DI 失败 → 进程起不来）。
 */
import { Injectable, Logger } from '@nestjs/common'
import { createHash } from 'crypto'
import { isProduction } from '../common/config'
import { Db } from '../common/db'
import type { QueryFn } from '../common/db'
import { StorageService } from '../common/storage'
import { resolveIndexPolicy } from '../privacy/place-index.policy'
import { EmbeddingClient } from './embedding-client'
import {
  rank,
  rankBm25,
  reciprocalRankFusion,
  tokenize,
  type LexicalRow,
  type RankedHit
} from './lexical'
import { parseIntent, type PlaceOption, type QueryIntent } from './query-intent'
import {
  DEGRADED_FROM,
  DEFAULT_TOP_K,
  ENGINE,
  resolveSearchConfig,
  type DegradedFrom,
  type Engine,
  type SearchConfig,
  type SearchHit,
  type SearchResult
} from './search.types'
import { demoTextFor } from './vocab'

const GET_TTL_S = Number(process.env.GET_TTL_S || 900)
/** 一轮索引扫描/召回的硬上限，避免恶意 top_k 之外的行全进内存 */
const MAX_CANDIDATES = 200
/** 向量值写库时统一版本号（P1 灰度换模型时再动） */
const INDEX_VERSION = 'v1'

interface Candidate extends RankedHit {}

/** 向量命中额外带 created（时间序 tie-break）；词面 RankedHit 没有这一列。 */
interface VecHit extends Candidate {
  created: number
}

/**
 * hybrid 分支独有的观测字段 —— 由 hybridSearch() 在扫描/融合后就地填写。
 * search() 持有这个可变对象，返回前把结果字段补齐后落一行 `search_observe`。
 * 只读日志、不进 SearchResult 契约，因此不违反「不新增响应字段」。
 */
interface ObserveExtra {
  rrfSecondPathCount: number
  topvectorCount: number
  scannedRows: number
  truncated: boolean
}

const emptyObserveExtra = (): ObserveExtra => ({
  rrfSecondPathCount: 0,
  topvectorCount: 0,
  scannedRows: 0,
  truncated: false
})

@Injectable()
export class SearchService {
  private readonly logger = new Logger('search')
  private readonly config: SearchConfig
  /**
   * 演示词表（`demoTextFor`）只在非生产环境启用，这是 INDEX_MODE 最容易被忽略的一条：
   *
   * 它按 `content_sha256` 取模从 12 条固定文案里挑一条当 search_text。于是「找海边」
   * 会命中大约 1/12 的照片 —— **与照片内容毫无关系**。在 e2e 里这很好（确定性、可断言），
   * 但在真实用户手里，它是「检索看起来能用，其实在骗你」，比搜不到恶劣得多：
   * 搜不到用户会去补标签，搜出错的东西用户会以为照片被换了。
   *
   * 生产环境下宁可返回 not_found（诚实的「没标注过」），也不许凭空造标签。
   */
  private readonly allowDemoVocab = !isProduction()

  constructor(
    private readonly db: Db,
    private readonly embedder: EmbeddingClient,
    private readonly storage: StorageService
  ) {
    // 启动自检：INDEX_MODE / SEARCH_ENGINE 矛盾在这里直接抛，绝不带病运行
    this.config = resolveSearchConfig()
    if (this.config.index_mode === 'real') {
      this.logger.log(`search_ready mode=real engine=${this.config.search_engine} embed_dim=${this.config.embed_dim}`)
    } else {
      this.logger.log(`search_ready mode=mock engine=${ENGINE.MOCK_LEXICAL}`)
    }
  }

  /** 入口 1..10，内核 clamp 9；parsed.top_k 回的就是这个值 */
  effectiveTopKFor(topK: number): number {
    const n = Number(topK)
    const k = Number.isFinite(n) && n > 0 ? Math.floor(n) : DEFAULT_TOP_K
    return Math.min(k, this.config.effective_top_k)
  }

  /** householdId 只能由 guard 注入；text 消费；topK 在内核 clamp */
  async search(householdId: string, text: string, topK: number, requestId = ''): Promise<SearchResult> {
    const started = Date.now()
    const k = this.effectiveTopKFor(topK)
    const intent = await this.parseIntent(householdId, text)
    const extra = emptyObserveExtra()
    const result = this.config.index_mode === 'mock'
      ? await this.lexicalSearch(householdId, intent, k, extra)
      : await this.hybridSearch(householdId, intent, k, requestId, extra)
    this.logObserve(text, householdId, requestId, result, extra, Date.now() - started)
    return result
  }

  /* ---------------- mock：进程内词面匹配 ---------------- */

  private async lexicalSearch(
    householdId: string,
    intent: QueryIntent,
    k: number,
    extra: ObserveExtra
  ): Promise<SearchResult> {
    const tokens = tokenize(intent.text)
    const filter = await this.assetFilter(intent, householdId)
    const rows = await this.db.query<any>(
      `SELECT a.id, a.created_at, a.content_sha256, a.captured_at, ai.search_text
         FROM assets a
         LEFT JOIN asset_index ai
           ON ai.asset_id = a.id AND ai.household_id = a.household_id
        WHERE a.household_id = $1 AND a.deleted_at IS NULL
          AND a.upload_status = 'verified' AND a.index_status = 'ready'
          ${filter.sql}
        ORDER BY a.created_at DESC, a.id DESC
        LIMIT $${filter.params.length + 2}`,
      [householdId, ...filter.params, MAX_CANDIDATES]
    )
    extra.scannedRows = rows.length
    const lexicalRows: LexicalRow[] = rows.map((r) => ({
      id: String(r.id),
      created_at: r.created_at,
      // 真实标签优先；未标注资产只在非生产环境按 sha 确定性兜底
      search_text: this.textOf(r)
    }))
    // 只有时间/地点、没有内容词：按时间倒序给过滤后的全部候选
    const candidates: Candidate[] = tokens.length
      ? rank(tokens, lexicalRows, k)
      : rows.slice(0, k).map((r) => ({
          id: String(r.id),
          score: 1,
          low_confidence: false
        }))
    const items = await this.toHits(householdId, candidates)
    return {
      status: items.length ? 'matched' : 'not_found',
      items,
      engine: ENGINE.MOCK_LEXICAL,
      degraded_from: DEGRADED_FROM.NONE,
      parsed: this.parsedOf(intent)
    }
  }

  /* ---------------- real：query 向量 → 余弦 → 降级 ---------------- */

  /**
   * keyset 分页扫描本户全部可检索资产（real 模式）。
   *
   * 为什么不再 `LIMIT 200`：按 `created_at DESC` 截断会让**上传早的老照片永远
   * 进不了候选集**——用户搜「去年夏天」，去年那批恰好最早传，返回 0 且无报错。
   * 全库可检索是 V1.6 R17「时间进入检索」的前提，不是性能优化。
   *
   * 为什么要有双预算：十万级库把全部 embedding 传进内存会拖死单次请求。行数
   * （scan_max_rows）与时间（scan_budget_ms）先到先停；超限由调用方把结果标
   * low_confidence 并照常返回，不假称「全库都看过了」。
   *
   * 为什么 keyset 而不是 OFFSET：深翻页不会越翻越慢；pglite 与 postgres 同一条 SQL。
   */
  private async scanCandidates(
    householdId: string,
    filter: { sql: string; params: any[] },
    budget: { batch: number; maxRows: number; budgetMs: number }
  ): Promise<{ rows: any[]; truncated: boolean }> {
    const rows: any[] = []
    const started = Date.now()
    let cursorAt: string | null = null
    let cursorId: string | null = null
    let truncated = false

    while (rows.length < budget.maxRows) {
      if (Date.now() - started > budget.budgetMs) {
        truncated = true
        break
      }
      const limit = Math.min(budget.batch, budget.maxRows - rows.length)
      const params: any[] = [householdId, ...filter.params]
      let keyset = ''
      if (cursorAt !== null) {
        // 占位从 filter 之后开始：householdId=$1，filter 占 $2..$n，游标接在后面
        const n = filter.params.length + 2
        keyset = `AND (a.created_at, a.id) < ($${n}, $${n + 1})`
        params.push(cursorAt, cursorId)
      }
      const limitIdx = params.length + 1
      params.push(limit)

      const batchRows = await this.db.query<any>(
        `SELECT a.id, a.created_at, a.content_sha256, ai.search_text, ai.embedding
           FROM assets a
           LEFT JOIN asset_index ai
             ON ai.asset_id = a.id AND ai.household_id = a.household_id
          WHERE a.household_id = $1 AND a.deleted_at IS NULL
            AND a.upload_status = 'verified' AND a.index_status = 'ready'
            ${filter.sql}
            ${keyset}
          ORDER BY a.created_at DESC, a.id DESC
          LIMIT $${limitIdx}`,
        params
      )
      if (batchRows.length === 0) break

      rows.push(...batchRows)
      const last = batchRows[batchRows.length - 1]
      cursorAt = isoOf(last.created_at)
      cursorId = String(last.id)
      // 不足一批 = 到底了，不用再发一轮空查询
      if (batchRows.length < limit) break
    }

    if (rows.length >= budget.maxRows) truncated = true
    return { rows, truncated }
  }

  private async hybridSearch(
    householdId: string,
    intent: QueryIntent,
    k: number,
    requestId: string,
    extra: ObserveExtra
  ): Promise<SearchResult> {
    const text = intent.text
    const filter = await this.assetFilter(intent, householdId)
    // 只有时间/地点：没有内容词可向量化，直接按时间倒序返回过滤结果
    if (!text.trim()) {
      const candidates = await this.recentFallback(householdId, k, intent)
      const items = await this.toHits(householdId, candidates)
      return {
        status: items.length ? 'matched' : 'not_found',
        items,
        engine: ENGINE.HYBRID,
        degraded_from: DEGRADED_FROM.NONE,
        parsed: this.parsedOf(intent)
      }
    }

    let queryVector: number[]
    try {
      const embedded = await this.embedder.embedQuery(text, householdId, requestId)
      queryVector = embedded.vector
    } catch {
      // 超时 / 5xx / 熔断 / 429：有候选就出图 + 角标，没候选就 not_found，契约不变
      this.logDegraded(ENGINE.RECENT_FALLBACK, householdId, requestId)
      const candidates = await this.recentFallback(householdId, k, intent)
      const items = await this.toHits(householdId, candidates)
      return {
        status: items.length ? 'matched' : 'not_found',
        items,
        engine: ENGINE.RECENT_FALLBACK,
        degraded_from: DEGRADED_FROM.HYBRID,
        parsed: this.parsedOf(intent)
      }
    }

    /*
     * LEFT JOIN 而不是 JOIN：`INDEX_MODE` 从 mock 切到 real 的瞬间，存量资产里必然有一批
     * 「index_status=ready 但还没有向量」（mock 档 confirm 直接置 ready，且不写 embedding）。
     * 用 INNER JOIN 它们会从候选集里**凭空消失**，既不能被向量命中、也不能进词面兜底 ——
     * 用户看到的是「照片还在，但一张都搜不到」，而且这种状态没有任何报错。
     * 改成 LEFT JOIN 后：没有向量的行 cosine 恒 0（自然被过滤），但只要它有真实标签，
     * 词面兜底仍然能命中；等 indexer 补齐向量后自动进入 hybrid。
     */
    const { rows, truncated } = await this.scanCandidates(householdId, filter, {
      batch: this.config.scan_batch,
      maxRows: this.config.scan_max_rows,
      budgetMs: this.config.scan_budget_ms
    })
    extra.scannedRows = rows.length
    extra.truncated = truncated

    /* 向量命中：跳过没有向量的行（mock→real 切换期的存量资产），它们交给下面的
     * 词面兜底。扫描被预算截断时，结果一律标 low_confidence —— 用户拿到的是
     * 「已扫描范围内最相关的 k 张」，而不是假装全库都看过了。 */
    const vectorHits: VecHit[] = []
    for (const r of rows) {
      const vec = toVector(r.embedding)
      if (vec.length === 0) continue // mock→real 切换期：有标签无向量，交给词面兜底
      const raw = cosine(queryVector, vec)
      if (raw <= 0) continue
      const score = round4(raw)
      vectorHits.push({
        id: String(r.id),
        created: timeOf(r.created_at),
        score,
        low_confidence: score < 0.5
      })
    }
    vectorHits.sort(compareCandidates)

    if (truncated) {
      for (const hit of vectorHits) hit.low_confidence = true
    }

    const topVector = vectorHits.slice(0, k)
    extra.topvectorCount = topVector.length
    const tokens = tokenize(text)
    const lexicalRows: LexicalRow[] = rows.map((r) => ({
      id: String(r.id),
      created_at: r.created_at,
      search_text: this.textOf(r)
    }))
    const keywordHits = rankBm25(tokens, lexicalRows, k)
    if (truncated) {
      for (const hit of keywordHits) hit.low_confidence = true
    }

    // Both rankers contribute when available. "Fused" is now the normal healthy path.
    if (keywordHits.length === 0 && topVector.length === 0) {
      return {
        status: 'not_found',
        items: [],
        engine: ENGINE.HYBRID,
        degraded_from: DEGRADED_FROM.NONE,
        parsed: this.parsedOf(intent)
      }
    }
    // R1 (BM25 验收指标 §5): 只有向量一路全空、纯靠词面兜底才算真降级。
    // 两路都有命中、只是词面更强时保持 hybrid —— 避免前端误报「只检查了部分照片」。
    // 观测专用：第二路（词面）独有的命中数，证明 BM25 真的在补位，不进响应契约。
    const vectorIds = new Set(topVector.map((h) => h.id))
    extra.rrfSecondPathCount = keywordHits.filter((h) => !vectorIds.has(h.id)).length
    const useKeyword = topVector.length === 0 && keywordHits.length > 0
    if (useKeyword) this.logDegraded(ENGINE.KEYWORD_FALLBACK, householdId, requestId)
    const chosen = reciprocalRankFusion(topVector, keywordHits, k)
    const items = await this.toHits(householdId, chosen)
    return {
      status: items.length ? 'matched' : 'not_found',
      items,
      engine: useKeyword ? ENGINE.KEYWORD_FALLBACK : ENGINE.HYBRID,
      degraded_from: useKeyword ? DEGRADED_FROM.HYBRID : DEGRADED_FROM.NONE,
      parsed: this.parsedOf(intent)
    }
  }

  /** 上游故障兜底：本户最近 ready 资产，score 固定 0.3、low_confidence 恒 true */
  private async recentFallback(householdId: string, k: number, intent: QueryIntent): Promise<Candidate[]> {
    const filter = await this.assetFilter(intent, householdId)
    const rows = await this.db.query<any>(
      `SELECT a.id FROM assets a
        WHERE a.household_id = $1 AND a.deleted_at IS NULL
          AND a.upload_status = 'verified' AND a.index_status = 'ready'
          ${filter.sql}
        ORDER BY a.captured_at DESC NULLS LAST, a.created_at DESC, a.id DESC
        LIMIT $${filter.params.length + 2}`,
      [householdId, ...filter.params, k]
    )
    return rows.map((r) => ({ id: String(r.id), score: 0.3, low_confidence: true }))
  }

  /** 解析查询：时间/地点来自本户已落库的数据，不猜、不调外部服务 */
  private async parseIntent(householdId: string, text: string): Promise<QueryIntent> {
    const places = await this.knownPlaces(householdId)
    return parseIntent(text, places)
  }

  /** 本户已落库的粗地名（只取文本，不取坐标）；限量防止大库把内存吃满 */
  private async knownPlaces(householdId: string): Promise<PlaceOption[]> {
    /*
     * 读取闸（架构 §3.4）：关闭地点索引后，本户已落库的粗地名不得再参与
     * 意图识别（place suggest），否则用户关了开关仍能"搜地名找到照片"。
     */
    const policy = await resolveIndexPolicy(this.db.query.bind(this.db) as QueryFn, householdId)
    if (!policy.enabled) return []
    const rows = await this.db.query<any>(
      `SELECT DISTINCT place_name, place_city, place_district
         FROM assets
        WHERE household_id = $1 AND deleted_at IS NULL
          AND (place_name <> '' OR place_city <> '' OR place_district <> '')
        LIMIT 200`,
      [householdId]
    )
    return rows.map((r) => ({
      name: String(r.place_name || ''),
      city: String(r.place_city || ''),
      district: String(r.place_district || '')
    }))
  }

  /** 时间 + 地点过滤；参数占位从 $2 开始，调用方负责补 householdId 与 LIMIT */
  private async assetFilter(
    intent: QueryIntent,
    householdId: string
  ): Promise<{ sql: string; params: any[] }> {
    const policy = await resolveIndexPolicy(this.db.query.bind(this.db) as QueryFn, householdId)
    const clauses: string[] = []
    const params: any[] = []
    let n = 2
    if (intent.timeRange) {
      clauses.push(`a.captured_at >= $${n} AND a.captured_at < $${n + 1}`)
      params.push(intent.timeRange.start.toISOString(), intent.timeRange.end.toISOString())
      n += 2
    }
    if (intent.place && policy.enabled) {
      clauses.push(`(a.place_city LIKE $${n} OR a.place_name LIKE $${n})`)
      params.push(`%${intent.place}%`)
      n += 1
    }
    return { sql: clauses.length ? 'AND ' + clauses.join(' AND ') : '', params }
  }

  private parsedOf(intent: QueryIntent): { time_range?: [string, string]; place?: string } {
    const out: { time_range?: [string, string]; place?: string } = {}
    if (intent.timeRange) {
      out.time_range = [intent.timeRange.start.toISOString(), intent.timeRange.end.toISOString()]
    }
    if (intent.place) out.place = intent.place
    return out
  }

  /**
   * 白名单二次校验：**全文件唯一**从 layers 取 L2.key 的地方。
   * 用动态 IN 占位符而非 ANY($2::uuid[])，pg 与 pglite 都吃这一套，无驱动差异。
   */
  private async toHits(householdId: string, candidates: readonly Candidate[]): Promise<SearchHit[]> {
    if (candidates.length === 0) return []
    const policy = await resolveIndexPolicy(this.db.query.bind(this.db) as QueryFn, householdId)
    const ids = Array.from(new Set(candidates.map((c) => String(c.id))))
    const placeholders = ids.map((_, i) => `$${i + 2}`).join(',')
    const rows = await this.db.query<any>(
      `SELECT id, layers, captured_at, place_name FROM assets
        WHERE household_id = $1 AND id IN (${placeholders})
          AND deleted_at IS NULL AND upload_status = 'verified' AND index_status = 'ready'`,
      [householdId, ...ids]
    )
    const allowed = new Map<string, any>(rows.map((r) => [String(r.id), r]))
    const items: SearchHit[] = []
    for (const candidate of candidates) {
      const row = allowed.get(String(candidate.id))
      if (!row) continue // 跨户 id / 已删 id / 状态不对：在这里被拦掉
      const key = row.layers?.L2?.key
      items.push({
        asset_id: String(row.id),
        score: candidate.score,
        low_confidence: candidate.low_confidence,
        thumb_url: key ? this.storage.presignGet(key, GET_TTL_S) : '',
        capture_time: row.captured_at ? new Date(row.captured_at).toISOString() : null,
        place_name: policy.enabled ? String(row.place_name || '') : ''
      })
    }
    return items
  }

  /**
   * 候选行的可检索文本。真实标签优先；没有标签时：
   *   - 非生产 → 按 sha 确定性兜底（保证 e2e 里「上传一张就能搜到」可复现）；
   *   - 生产   → 空串（rank 会自然剔除）。宁可 not_found，也不许凭空造标签。
   */
  private textOf(row: { search_text?: string | null; content_sha256?: string | null }): string {
    const seeded = String(row.search_text || '').trim()
    if (seeded) return seeded
    return this.allowDemoVocab ? demoTextFor(row.content_sha256) : ''
  }

  private logDegraded(engine: Engine, householdId: string, requestId: string): void {
    this.logger.warn(
      `search_degraded engine=${engine} degraded_from=hybrid household=${householdId} trace=${requestId || '-'}`
    )
  }

  /**
   * BM25 验收指标 §4：一行结构化日志，字段口径见 docs/prd/BM25混合排序-验收指标.md。
   * 隐私纪律（沿用 V1.7 §3.1）：query 只记字符数不记原文；household 取 sha256 前 12 位；
   * 坐标 / 原图 / EXIF 一律不落日志。
   */
  private logObserve(
    text: string,
    householdId: string,
    requestId: string,
    result: SearchResult,
    extra: ObserveExtra,
    latencyMs: number
  ): void {
    const payload = {
      event: 'search_observe',
      trace: requestId || '-',
      household: createHash('sha256').update(householdId).digest('hex').slice(0, 12),
      query_len: Array.from(text).length,
      status: result.status,
      engine: result.engine,
      degraded_from: result.degraded_from,
      hit_count: result.items.length,
      low_conf_count: result.items.filter((h) => h.low_confidence).length,
      rrf_second_path_count: extra.rrfSecondPathCount,
      topvector_count: extra.topvectorCount,
      scanned_rows: extra.scannedRows,
      truncated: extra.truncated,
      latency_ms: latencyMs
    }
    this.logger.log(JSON.stringify(payload))
  }
}

/* ---------------- 纯函数 ---------------- */

function timeOf(v: string | Date): number {
  const t = new Date(v).getTime()
  return Number.isFinite(t) ? t : 0
}

/** score DESC → created_at DESC → id DESC（与 lexical.rank 同序） */
function compareCandidates(
  a: { id: string; score: number; created: number },
  b: { id: string; score: number; created: number }
): number {
  if (a.score !== b.score) return b.score - a.score
  if (a.created !== b.created) return b.created - a.created
  return a.id === b.id ? 0 : a.id < b.id ? 1 : -1
}

/**
 * 游标时间归一化：pg 返回 Date，fakeDb / pglite 可能返回字符串。
 * keyset 比较要可比的 ISO 串；解析失败时原样返回（宁可下一页空，不要错序）。
 */
function isoOf(raw: unknown): string {
  if (raw instanceof Date) return raw.toISOString()
  const d = new Date(String(raw))
  return Number.isNaN(d.getTime()) ? String(raw) : d.toISOString()
}

/** pg / pglite 对 float8[] 的返回形态可能是 number[] 或 '{...}' 字符串，两种都吃 */
function toVector(raw: unknown): number[] {
  if (Array.isArray(raw)) {
    return raw.map((v) => Number(v)).filter((v) => Number.isFinite(v))
  }
  if (typeof raw === 'string') {
    const inner = raw.trim().replace(/^\{/, '').replace(/\}$/, '')
    if (!inner) return []
    return inner
      .split(',')
      .map((v) => Number(v.trim()))
      .filter((v) => Number.isFinite(v))
  }
  return []
}

function cosine(a: readonly number[], b: readonly number[]): number {
  if (a.length === 0 || b.length === 0 || a.length !== b.length) return 0
  let dot = 0
  let na = 0
  let nb = 0
  for (let i = 0; i < a.length; i++) {
    dot += a[i] * b[i]
    na += a[i] * a[i]
    nb += b[i] * b[i]
  }
  if (na <= 0 || nb <= 0) return 0
  return dot / (Math.sqrt(na) * Math.sqrt(nb))
}

function round4(v: number): number {
  return Math.round(v * 10000) / 10000
}
