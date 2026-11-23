/**
 * label-text.ts — caption / tags → asset_index.search_text 的**唯一装配点**（纯函数）
 *
 * 为什么收成一个纯函数：
 *   1. confirm（单张补标签）与 scripts/label_assets.mjs（存量批量补标签）必须用**同一份**校验，
 *      否则「接口能写进去的文本」和「脚本能写进去的文本」迟早漂成两套口径；
 *   2. 它无 Nest / 无 DB / 无时钟 —— 可以直接被 node require 做单测，也可以在脚本里复用；
 *   3. 索引内核（search.service / indexer.service / lexical / vocab）一行都不用改：
 *      mock 模式读到 search_text 就用真文本命中，real 模式由 indexer 照常取 embedding，
 *      `source` 只做来源标注（seed | demo-vocab | pipeline）。
 *
 * 落库后果只有一条：asset_index.search_text（+ source='pipeline'）。
 * 本文件**不决定** household_id / asset_id / embedding / index_status —— 那些全在服务端派生。
 *
 * 安全边界（本文件负责）：
 *   - 长度：caption 200 码点、单条 tag 32 码点、标签 12 条、拼出文本 512 码点；
 *   - 字符：剥掉 C0 控制符与 DEL（会污染日志与 DB 文本列），空白折叠；
 *   - 类型：caption 必须字符串、tags 必须字符串数组，错就是 400，绝不「尽力猜」。
 *   - **不负责**拦 household_id 之类注入键：全局 NoHouseholdIdGuard（common/http.ts
 *     assertNoHouseholdId）在进 Controller 之前就 400 了，这里再拦一遍只会两处口径分叉。
 */

import { badRequest } from '../common/http'

/**
 * 标签文本的硬上限。**码点（Array.from）**而非 UTF-16 code unit：
 * 一个 emoji / 生僻字在 JS 里占 2 个 unit，按 unit 计会让「200 字」变成「100 字」，
 * 中文和 emoji 混排时用户看到的字数与系统判的字数不一致。
 */
export const LABEL_LIMITS = Object.freeze({
  /** caption 最大码点数 */
  caption: 200,
  /** tags 最多条数（去重后） */
  tags: 12,
  /** 单条 tag 最大码点数 */
  tag: 32,
  /** 拼出的 search_text 最大码点数（与 asset_index.search_text 的使用口径对齐） */
  searchText: 512
})

/** C0 控制符 + DEL。\t \n 也算：caption 是单行短语，换行只会在日志里撕成两行。 */
const CONTROL_CHARS = /[\x00-\x1F\x7F]/g

/** 装配结果：text 落库，tags 只用于日志计数（不回显内容，隐私） */
export interface BuiltLabel {
  text: string
  tags: string[]
}

/** 按码点截断；不做「按词截断」，标签是短语，截断位置不必语义完整 */
function clampCodePoints(value: string, max: number): string {
  const chars = Array.from(value)
  return chars.length <= max ? value : chars.slice(0, max).join('')
}

/**
 * 统一清洗：控制符 → 空格（不是直接删，否则 `A\x00B` 会粘成 `AB`）→ 折叠空白 → trim → 限长。
 * 折叠放在截断之后再补一次，避免截断点正好落在空格上留下尾随空格。
 */
function sanitize(value: string, max: number): string {
  const stripped = String(value).replace(CONTROL_CHARS, ' ')
  const collapsed = stripped.replace(/\s+/g, ' ').trim()
  return clampCodePoints(collapsed, max).replace(/\s+/g, ' ').trim()
}

/** caption：null/undefined/空串 → ''（等于没填）；非字符串 → 400（不静默 toString 一个对象） */
function normalizeCaption(caption: string | null | undefined): string {
  if (caption === undefined || caption === null) return ''
  if (typeof caption !== 'string') {
    throw badRequest('INVALID_ARGUMENT', 'caption 必须是字符串')
  }
  return sanitize(caption, LABEL_LIMITS.caption)
}

/**
 * tags：逐项清洗 → 丢空项 → 去重 → 限 12 条 → 限 32 码点。
 * 类型错误（不是数组 / 某一项不是字符串）一律 400：标签是结构化数据，
 * 悄悄丢弃会让「我以为标了」变成脏数据，在检索质量排查里极难回溯。
 * 超过 12 条 / 单条超长则**静默截断**：那是量的问题，不该让整次上传失败。
 */
function normalizeTags(tags: unknown): string[] {
  if (tags === undefined || tags === null) return []
  if (!Array.isArray(tags)) {
    throw badRequest('INVALID_ARGUMENT', 'tags 必须是字符串数组')
  }
  const out: string[] = []
  const seen = new Set<string>()
  for (const raw of tags) {
    if (typeof raw !== 'string') {
      throw badRequest('INVALID_ARGUMENT', 'tags 的每一项都必须是字符串')
    }
    const tag = sanitize(raw, LABEL_LIMITS.tag)
    if (!tag) continue // 空白项直接丢，不占名额
    if (seen.has(tag)) continue // 去重（区分大小写）：重复项也不占名额
    seen.add(tag)
    if (out.length >= LABEL_LIMITS.tags) continue // 满 12 条后多余标签丢弃
    out.push(tag)
  }
  return out
}

/**
 * 把 caption + tags 装成 asset_index.search_text。
 *
 * @param caption 人写的描述，可为 null/undefined
 * @param tags    标签数组（unknown 类型入参，函数内部校验）
 * @returns null = 这次没有任何有效标签，调用方**不要写 asset_index**
 *          （保持 demo-vocab / seed 兜底，既有上传行为逐字节不变）；
 *          非 null = {text, tags}，调用方原样写入 search_text 并标 source='pipeline'。
 */
export function buildSearchText(
  caption: string | null | undefined,
  tags: unknown
): BuiltLabel | null {
  const cleanCaption = normalizeCaption(caption)
  const cleanTags = normalizeTags(tags)
  if (!cleanCaption && cleanTags.length === 0) return null

  const parts = [cleanCaption, cleanTags.join(' ')].filter((part) => part.length > 0)
  const text = sanitize(parts.join(' '), LABEL_LIMITS.searchText)
  if (!text) return null // 全是空白 / 控制符，等于没填
  return { text, tags: cleanTags }
}
