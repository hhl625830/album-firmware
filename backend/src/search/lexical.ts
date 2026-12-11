/**
 * lexical.ts — 确定性词面匹配纯函数（无 Nest / 无 DB / 无时钟）
 *
 * 算法（架构 §3.2）：
 *   1. 归一化：小写 → 去标点/符号 → 去停用词（含中文串内部）→ 折空白；
 *   2. 分词：连续中文 2-gram 滑窗（长度 1 保留单字）；英文/数字按空白整词；
 *      同义词归一 + 去重；
 *   3. 计分：每个 query token 在归一化后的 search_text 中出现记 1 分，
 *      score = 命中数 / 总 token 数 ∈ (0, 1]；
 *   4. 排序：score DESC → created_at DESC → id DESC；score = 0 不入候选。
 *
 * 纪律：本文件禁止 Date.now() 参与排序/计分；created_at 来自 DB，是稳定快照。
 */
import { STOPWORDS, SYNONYMS } from './vocab'

export interface LexicalRow {
  id: string
  created_at: string | Date
  /** 已由调用方完成 COALESCE：种子文本或 demoTextFor 兜底 */
  search_text: string
}

export interface RankedHit {
  id: string
  score: number
  low_confidence: boolean
}

/** 小写 → 去标点 → 去停用词（子串级，中文没有空格也要能去掉「的」）→ 折空白 */
export function normalize(text: string): string {
  let out = String(text || '')
    .toLowerCase()
    .replace(/[\p{P}\p{S}]/gu, ' ')
  for (const word of STOPWORDS) {
    if (word) out = out.split(word).join(' ')
  }
  return out.replace(/\s+/g, ' ').trim()
}

/** 中文 2-gram + 英文整词 + 同义词归一 + 去重 */
export function tokenize(text: string): string[] {
  return Array.from(new Set(tokenizeTerms(text)))
}

/** Tokenize without de-duplication so document term frequency remains available to BM25. */
function tokenizeTerms(text: string): string[] {
  const tokens: string[] = []
  for (const seg of normalize(text).split(' ')) {
    if (!seg) continue
    if (/^[\x00-\x7f]+$/.test(seg)) {
      tokens.push(seg)
      continue
    }
    const chars = Array.from(seg)
    if (chars.length === 1) {
      tokens.push(chars[0])
    } else {
      for (let i = 0; i < chars.length - 1; i++) tokens.push(chars[i] + chars[i + 1])
    }
  }
  return tokens.map((t) => SYNONYMS[t] || t)
}

/** 命中数 / 总 token 数；search_text 侧也做同义词归一，避免「沙滩」漏掉「海边」 */
export function score(tokens: readonly string[], searchText: string): number {
  if (tokens.length === 0) return 0
  let haystack = normalize(searchText)
  for (const [variant, canonical] of Object.entries(SYNONYMS)) {
    if (variant !== canonical && haystack.includes(variant)) {
      haystack = haystack.split(variant).join(canonical)
    }
  }
  let hits = 0
  for (const token of tokens) {
    if (token && haystack.includes(token)) hits++
  }
  return hits / tokens.length
}

/** 稳定倒序比较器（不依赖 localeCompare，避免不同 Node locale 下顺序漂移） */
function desc<T extends string>(a: T, b: T): number {
  return a === b ? 0 : a < b ? 1 : -1
}

function timeOf(v: string | Date): number {
  const t = new Date(v).getTime()
  return Number.isFinite(t) ? t : 0
}

/** 排名：score DESC → created_at DESC → id DESC；score=0 剔除；topK 由调用方 clamp */
export function rank(tokens: readonly string[], rows: readonly LexicalRow[], k: number): RankedHit[] {
  if (tokens.length === 0 || k <= 0) return []
  const scored = rows
    .map((row) => ({
      id: String(row.id),
      value: score(tokens, row.search_text || ''),
      created: timeOf(row.created_at)
    }))
    .filter((row) => row.value > 0)

  scored.sort((a, b) => {
    if (a.value !== b.value) return b.value - a.value
    if (a.created !== b.created) return b.created - a.created
    return desc(a.id, b.id)
  })

  return scored.slice(0, k).map((row) => ({
    id: row.id,
    score: row.value,
    low_confidence: row.value < 0.5
  }))
}

/**
 * BM25 lexical ranking for hybrid search. The returned score keeps the existing
 * overlap/confidence contract; BM25 only determines lexical rank.
 */
export function rankBm25(tokens: readonly string[], rows: readonly LexicalRow[], k: number): RankedHit[] {
  const queryTerms = Array.from(new Set(tokens.filter(Boolean)))
  if (queryTerms.length === 0 || rows.length === 0 || k <= 0) return []

  const docs = rows.map((row) => {
    const terms = tokenizeTerms(row.search_text || '')
    const frequencies = new Map<string, number>()
    for (const term of terms) frequencies.set(term, (frequencies.get(term) || 0) + 1)
    return {
      id: String(row.id),
      created: timeOf(row.created_at),
      length: terms.length,
      frequencies,
      confidence: score(queryTerms, row.search_text || '')
    }
  })

  const averageLength = docs.reduce((sum, doc) => sum + doc.length, 0) / docs.length
  const documentFrequency = new Map<string, number>()
  for (const term of queryTerms) {
    documentFrequency.set(term, docs.reduce((count, doc) => count + Number(doc.frequencies.has(term)), 0))
  }

  const k1 = 1.2
  const b = 0.75
  const ranked = docs
    .map((doc) => {
      let bm25 = 0
      for (const term of queryTerms) {
        const frequency = doc.frequencies.get(term) || 0
        if (frequency === 0) continue
        const df = documentFrequency.get(term) || 0
        const idf = Math.log(1 + (docs.length - df + 0.5) / (df + 0.5))
        const lengthNorm = averageLength > 0 ? doc.length / averageLength : 0
        const denominator = frequency + k1 * (1 - b + b * lengthNorm)
        bm25 += idf * (frequency * (k1 + 1)) / denominator
      }
      return { ...doc, bm25 }
    })
    .filter((doc) => doc.bm25 > 0)

  ranked.sort((a, b) => {
    if (a.bm25 !== b.bm25) return b.bm25 - a.bm25
    if (a.created !== b.created) return b.created - a.created
    return desc(a.id, b.id)
  })

  return ranked.slice(0, k).map((doc) => ({
    id: doc.id,
    score: doc.confidence,
    low_confidence: doc.confidence < 0.5
  }))
}

/**
 * Fuse already-ranked lists. Scores keep the primary ranker's meaning when a hit
 * appears in both lists; secondary-only hits retain their own source score.
 */
export function reciprocalRankFusion(
  first: readonly RankedHit[],
  second: readonly RankedHit[],
  k: number
): RankedHit[] {
  if (k <= 0) return []
  const rankConstant = 60
  const fused = new Map<
    string,
    { score: number; low_confidence: boolean; fusionScore: number; rankSum: number }
  >()

  for (const list of [first, second]) {
    for (let i = 0; i < list.length; i++) {
      const hit = list[i]
      const current = fused.get(hit.id)
      const contribution = 1 / (rankConstant + i + 1)
      if (!current) {
        fused.set(hit.id, {
          score: hit.score,
          low_confidence: hit.low_confidence,
          fusionScore: contribution,
          rankSum: i + 1
        })
      } else {
        current.fusionScore += contribution
        current.rankSum += i + 1
      }
    }
  }

  return Array.from(fused, ([id, hit]) => ({ id, ...hit }))
    .sort((a, b) => {
      if (a.fusionScore !== b.fusionScore) return b.fusionScore - a.fusionScore
      if (a.rankSum !== b.rankSum) return a.rankSum - b.rankSum
      return desc(a.id, b.id)
    })
    .slice(0, k)
    .map(({ id, score, low_confidence }) => ({ id, score, low_confidence }))
}
