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
  const canonical = tokens.map((t) => SYNONYMS[t] || t)
  return Array.from(new Set(canonical))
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
