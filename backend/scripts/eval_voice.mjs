#!/usr/bin/env node
/**
 * eval_voice.mjs — 语音检索链路的离线可复现评测（域 B）
 *
 * 用法：
 *   node scripts/eval_voice.mjs          # 人类可读摘要表
 *   node scripts/eval_voice.mjs --json    # 机器可读报告（stdout 只有 JSON）
 *
 * 为什么要有这个脚本：语音检索的准确率不能靠「喊一声看看出不出图」判定 ——
 * 那种验收换个说法就换一个结论，也无法回答「今天是比上周好了还是坏了」。
 * 这里把「同一批 query + 同一批 search_text → 同一批命中」钉成可复跑的数值门禁。
 *
 * 四条可复现纪律（缺一条，数字就不可信）：
 *   1. 不联网、不连 DB、不碰 ai-service：只 require dist 里的纯函数（tokenize / rank）；
 *   2. 不读墙钟参与判定：created_at 全部用固定字符串 EVAL_CREATED_AT（排序的第三条键
 *      依赖时间，喂 now() 会让同一份输入两次跑出不同顺序 → P0-3 直接红）；
 *   3. 不用随机数、不做抽样：逐条跑完全部 query，指标是确定性的；
 *      avg_elapsed_ms 只展示、不参与门禁（它是机器噪声，不是产品结论）；
 *   4. 词表只有一个来源：EVAL_SEARCH_TEXT 从 scripts/seed_search_text.mjs import 复用，
 *      不复制第二份 —— 两份词表必然漂移，漂移后评测数字就与线上无关。
 *
 * 判定口径（与 PRD A11「语音与文字命中同一批资产」对应的最小可测形式）：
 *   - 命中 = 返回 id 集合 ∩ expected 非空；
 *   - recall@k = |top-k ∩ expected| / |expected|，逐条正例计算后取均值
 *     （expected 允许多值：e01/e12/e17 都是「海边的照片」的合理答案，硬绑一条会把
 *      合理答案算成漏检）；
 *   - false_positive_rate = 返回非空的真负例数 / 真负例总数（expected 为 [] 的条目）；
 *   - empty_result_rate = 零候选的 query 占比（含负例，用于观察是否退化成「干脆不返回」）。
 *
 * 退出码：0 通过；1 指标未达标或热词表含垃圾词；2 环境/输入不可用（缺 dist、缺 fixture、
 * fixture 结构不合法）—— 2 与 1 必须分开，「跑不起来」不能被误读成「跑出来不合格」。
 */
import { createRequire } from 'node:module'
import { existsSync, readFileSync } from 'node:fs'
import path from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'

const require = createRequire(import.meta.url)
const __dirname = path.dirname(fileURLToPath(import.meta.url))
const ROOT = path.resolve(__dirname, '..')

const LEXICAL_PATH = path.join(ROOT, 'dist', 'search', 'lexical.js')
const SEED_SCRIPT_PATH = path.join(__dirname, 'seed_search_text.mjs')
const EVAL_SET_PATH = path.join(ROOT, 'test', 'fixtures', 'voice-eval-set.json')
const HOTWORDS_PATH = path.join(ROOT, 'test', 'fixtures', 'voice-hotwords.json')

/* ---------------- 门禁阈值（在这里改，并在注释里写清理由） ---------------- */

/**
 * 候选上限。必须与 voice.service.ts 的 VOICE_TOP_K 和固件 app_search.h 的
 * APP_SEARCH_MAX 取同一个值（9）：设备只有 9 个候选槽，云端拿 20 条去评判
 * 会得到一个设备根本显示不出来的「召回率」，那是自欺。
 */
const TOP_K = 9

/**
 * recall@9 门限 0.90：语音是设备端唯一入口，漏检在用户侧表现为「相册里明明有却说出没有」，
 * 比多返回一张更伤信任。9 条候选里连 1 条正确都拿不到，等于这条链路对这句话失效。
 * 留 10% 余量是为了容纳已知词表缺口（见 known_gaps）—— 缺口属后续需求，
 * 不该让每一份构建都变红，也不该被悄悄忘掉（所以缺口单列成一张表持续暴露）。
 */
const MIN_RECALL_AT_9 = 0.9

/**
 * FPR 门限 0.34：真负例（词表里确实没有的主题）返回任何东西都是「瞎猜」。
 * 0.34 ≈ 每 3 条无关口令最多允许 1 条乱出图；再高就会退化成「说什么都能翻出照片」，
 * 用户会立刻不相信这个功能。负例侧从严，因为误报比漏报更伤可用性。
 */
const MAX_FALSE_POSITIVE_RATE = 0.34

/**
 * 固定 created_at。全部资产同一时间戳 → 排序实际只用 score DESC → id DESC，完全可复现；
 * 用 now() 会让「同分时谁在前」随运行时刻漂移，同一份输入两次跑出两个 recall@1。
 */
const EVAL_CREATED_AT = '2025-01-01T00:00:00Z'

/** fixture 允许的 6 个类别与各自的硬性约束（最少条数 / 最少字数 / 是否必须为空 expected） */
const CATEGORY_RULES = Object.freeze({
  口语虚词: { min: 4, minChars: 0, expectEmpty: false },
  同义词: { min: 4, minChars: 0, expectEmpty: false },
  家庭词: { min: 4, minChars: 0, expectEmpty: false },
  长句: { min: 4, minChars: 31, expectEmpty: false },
  空与极短: { min: 4, minChars: 0, expectEmpty: true },
  无匹配: { min: 4, minChars: 0, expectEmpty: true }
})

const JSON_MODE = process.argv.slice(2).includes('--json')

/* ---------------- 基础设施：失败要「响」，不许静默 ---------------- */

class FatalError extends Error {
  constructor(message, code) {
    super(message)
    this.name = 'FatalError'
    this.code = code
  }
}

function fail(message, code = 2) {
  throw new FatalError(message, code)
}

function readJson(filePath, label) {
  if (!existsSync(filePath)) fail(`缺少${label}：${filePath}`, 2)
  let raw = ''
  try {
    raw = readFileSync(filePath, 'utf8')
  } catch (e) {
    fail(`读取${label}失败：${filePath}（${e && e.message ? e.message : String(e)}）`, 2)
  }
  try {
    return JSON.parse(raw)
  } catch (e) {
    fail(`${label}不是合法 JSON：${filePath}（${e && e.message ? e.message : String(e)}）`, 2)
  }
  return null
}

/* ---------------- 终端表格：中文按双宽计算，否则列会错位 ---------------- */

function displayWidth(text) {
  let width = 0
  for (const ch of String(text)) {
    const cp = ch.codePointAt(0)
    /* 粗口径：CJK / 全角标点 / 假名 / 谚文 按 2 列。评测表只含中文与 ASCII，够用。 */
    const wide =
      (cp >= 0x1100 && cp <= 0x115f) ||
      (cp >= 0x2e80 && cp <= 0xa4cf) ||
      (cp >= 0xac00 && cp <= 0xd7a3) ||
      (cp >= 0xf900 && cp <= 0xfaff) ||
      (cp >= 0xfe30 && cp <= 0xfe6f) ||
      (cp >= 0xff00 && cp <= 0xff60) ||
      (cp >= 0xffe0 && cp <= 0xffe6)
    width += wide ? 2 : 1
  }
  return width
}

/** 超宽则截断并补「…」，不足补空格；截断按码点，不切半个汉字 */
function padCell(text, width) {
  const str = String(text ?? '')
  if (displayWidth(str) > width) {
    let out = ''
    let used = 0
    for (const ch of str) {
      const w = displayWidth(ch)
      if (used + w > width - 1) break
      out += ch
      used += w
    }
    return out + '…' + ' '.repeat(Math.max(0, width - used - 1))
  }
  return str + ' '.repeat(width - displayWidth(str))
}

function fmt(value) {
  return Number.isFinite(value) ? value.toFixed(3) : 'n/a'
}

function mean(values) {
  const usable = values.filter((v) => typeof v === 'number' && Number.isFinite(v))
  if (usable.length === 0) return 0
  return usable.reduce((sum, v) => sum + v, 0) / usable.length
}

/* ---------------- 主流程 ---------------- */

async function main() {
  /* ---- 1. 载入被测纯函数（缺 dist 就点名提示，不替用户 build） ---- */
  if (!existsSync(LEXICAL_PATH)) {
    fail(
      `找不到 ${path.relative(ROOT, LEXICAL_PATH)}：请先在 backend 目录执行 npm run build` +
        `（本脚本不自动构建，避免评测悄悄跑在一份过期的 dist 上）`,
      2
    )
  }

  const lexical = require(LEXICAL_PATH)
  const { tokenize, rank } = lexical
  if (typeof tokenize !== 'function' || typeof rank !== 'function') {
    fail(`${path.relative(ROOT, LEXICAL_PATH)} 未导出 tokenize/rank，dist 与源码不同步，请 npm run build`, 2)
  }

  /* ---- 2. 复用唯一词表来源 ---- */
  /* dynamic import：seed_search_text.mjs 是 ESM，且已加「直接运行才执行 main()」守卫，
   * 因此 import 只取 EVAL_SEARCH_TEXT，不会触发写库。 */
  const seedModule = await import(pathToFileURL(SEED_SCRIPT_PATH).href)
  const EVAL_SEARCH_TEXT = seedModule.EVAL_SEARCH_TEXT
  if (!EVAL_SEARCH_TEXT || typeof EVAL_SEARCH_TEXT !== 'object') {
    fail('scripts/seed_search_text.mjs 未导出 EVAL_SEARCH_TEXT', 2)
  }

  const rows = Object.entries(EVAL_SEARCH_TEXT).map(([id, text]) => ({
    id,
    created_at: EVAL_CREATED_AT,
    search_text: String(text ?? '')
  }))
  const knownIds = new Set(rows.map((row) => row.id))
  if (rows.length !== 20) {
    /* 与 seed 脚本同一纪律：评测集少一条，「相关性」就悄悄少一个答案 —— 绝不静默 */
    fail(`EVAL_SEARCH_TEXT 应为 20 条，实际 ${rows.length} 条；评测口径变了必须显式改本脚本`, 2)
  }

  /* ---- 3. 校验评测集结构（结构不合法就别谈分数） ---- */
  const evalSet = readJson(EVAL_SET_PATH, '语音评测集')
  const queries = Array.isArray(evalSet?.queries) ? evalSet.queries : []
  if (queries.length === 0) fail(`语音评测集 ${EVAL_SET_PATH} 没有 queries`, 2)

  const knownGaps = Array.isArray(evalSet?.known_gaps) ? evalSet.known_gaps : []
  const structuralIssues = []
  const seenIds = new Set()

  for (const [index, query] of queries.entries()) {
    const at = `queries[${index}]`
    const id = String(query?.id ?? '')
    if (!id) structuralIssues.push(`${at} 缺 id`)
    else if (seenIds.has(id)) structuralIssues.push(`${at} id 重复：${id}`)
    else seenIds.add(id)

    const rule = CATEGORY_RULES[query?.category]
    if (!rule) structuralIssues.push(`${id || at} category 非法：${query?.category}`)
    if (typeof query?.text !== 'string') {
      structuralIssues.push(`${id || at} text 必须是字符串（空串合法）`)
      continue
    }
    const charCount = Array.from(query.text).length
    if (rule && charCount < rule.minChars) {
      structuralIssues.push(`${id} 属于「${query.category}」但只 ${charCount} 字，要求 ≥${rule.minChars} 字`)
    }
    if (!Array.isArray(query?.expected)) {
      structuralIssues.push(`${id} expected 必须是数组（空数组表示真负例）`)
      continue
    }
    if (rule && rule.expectEmpty && query.expected.length > 0) {
      structuralIssues.push(`${id} 属于「${query.category}」，expected 必须为 []`)
    }
    if (rule && !rule.expectEmpty && query.expected.length === 0) {
      structuralIssues.push(`${id} 属于「${query.category}」，expected 不得为空（这是一条正例）`)
    }
    for (const expectedId of query.expected) {
      if (!knownIds.has(String(expectedId))) {
        structuralIssues.push(`${id} expected 引用了不存在的主题码：${expectedId}（只允许 e01..e20）`)
      }
    }
  }

  for (const [category, rule] of Object.entries(CATEGORY_RULES)) {
    const count = queries.filter((q) => q?.category === category).length
    if (count < rule.min) structuralIssues.push(`类别「${category}」只有 ${count} 条，要求 ≥${rule.min} 条`)
  }

  const negativeCount = queries.filter((q) => Array.isArray(q.expected) && q.expected.length === 0).length
  if (negativeCount < 3) {
    structuralIssues.push(`真负例只有 ${negativeCount} 条，要求 ≥3 条（否则 FPR 没有统计意义）`)
  }

  if (structuralIssues.length > 0) {
    fail(`评测集不合法（${EVAL_SET_PATH}）：\n  - ${structuralIssues.join('\n  - ')}`, 2)
  }

  /* ---- 4. 逐条跑评测 ---- */
  const results = queries.map((query) => {
    const expected = (query.expected || []).map(String)
    const startedAt = process.hrtime.bigint()
    const tokens = tokenize(query.text)
    const ranked = rank(tokens, rows, TOP_K)
    const elapsedMs = Number(process.hrtime.bigint() - startedAt) / 1e6

    const returned = ranked.map((hit) => hit.id)
    const expectedSet = new Set(expected)
    const topK = (k) => returned.slice(0, k)
    /* 正例：|top-k ∩ expected| / |expected|；负例没有召回率概念，返回 null 由聚合跳过 */
    const recallAt = (k) =>
      expectedSet.size === 0 ? null : topK(k).filter((id) => expectedSet.has(id)).length / expectedSet.size
    const isNegative = expectedSet.size === 0

    return {
      id: String(query.id),
      category: String(query.category),
      text: String(query.text),
      why: String(query.why ?? ''),
      tokens,
      expected,
      returned,
      scores: ranked.map((hit) => ({ id: hit.id, score: hit.score, low_confidence: hit.low_confidence })),
      top: returned[0] ?? null,
      hit: !isNegative && returned.some((id) => expectedSet.has(id)),
      isPositive: !isNegative,
      isNegative,
      falsePositive: isNegative && returned.length > 0,
      recall_at_1: recallAt(1),
      recall_at_5: recallAt(5),
      recall_at_9: recallAt(9),
      elapsed_ms: elapsedMs
    }
  })

  /* ---- 5. 聚合指标 ---- */
  const positives = results.filter((r) => r.isPositive)
  const negatives = results.filter((r) => r.isNegative)
  const falsePositives = negatives.filter((r) => r.falsePositive)

  const metrics = {
    recall_at_1: mean(positives.map((r) => r.recall_at_1)),
    recall_at_5: mean(positives.map((r) => r.recall_at_5)),
    recall_at_9: mean(positives.map((r) => r.recall_at_9)),
    false_positive_rate: negatives.length === 0 ? 0 : falsePositives.length / negatives.length,
    empty_result_rate: results.length === 0 ? 0 : results.filter((r) => r.returned.length === 0).length / results.length,
    positive_hit_count: positives.filter((r) => r.hit).length,
    avg_elapsed_ms: mean(results.map((r) => r.elapsed_ms)),
    total_queries: results.length,
    positives: positives.length,
    negatives: negatives.length,
    false_positives: falsePositives.length
  }

  const categories = {}
  for (const category of Object.keys(CATEGORY_RULES)) {
    const bucket = results.filter((r) => r.category === category)
    const bucketPositives = bucket.filter((r) => r.isPositive)
    const bucketNegatives = bucket.filter((r) => r.isNegative)
    categories[category] = {
      count: bucket.length,
      positives: bucketPositives.length,
      negatives: bucketNegatives.length,
      recall_at_1: mean(bucketPositives.map((r) => r.recall_at_1)),
      recall_at_5: mean(bucketPositives.map((r) => r.recall_at_5)),
      recall_at_9: mean(bucketPositives.map((r) => r.recall_at_9)),
      false_positive_rate:
        bucketNegatives.length === 0
          ? 0
          : bucketNegatives.filter((r) => r.falsePositive).length / bucketNegatives.length,
      empty_result_rate: bucket.length === 0 ? 0 : bucket.filter((r) => r.returned.length === 0).length / bucket.length,
      misses: bucket.filter((r) => r.isPositive && !r.hit).map((r) => r.id),
      false_positive_ids: bucket.filter((r) => r.falsePositive).map((r) => r.id)
    }
  }

  /* ---- 6. 热词表校验：只允许「分词后非空」的真词 ---- */
  const hotwordDoc = readJson(HOTWORDS_PATH, '家庭热词表')
  const hotwords = Array.isArray(hotwordDoc?.words) ? hotwordDoc.words : []
  if (hotwords.length === 0) fail(`家庭热词表 ${HOTWORDS_PATH} 没有 words`, 2)

  const hotwordIssues = []
  const seenWords = new Set()
  const hotwordReport = hotwords.map((word, index) => {
    const text = typeof word === 'string' ? word : ''
    const tokens = tokenize(text)
    if (!text.trim()) hotwordIssues.push(`words[${index}] 是空字符串`)
    else if (seenWords.has(text)) hotwordIssues.push(`words[${index}] 重复：${text}`)
    else if (tokens.length === 0) hotwordIssues.push(`words[${index}] 分词后为空（纯标点/符号垃圾）：${text}`)
    seenWords.add(text)
    return { word: text, tokens }
  })

  /* ---- 7. 已知词表缺口：只报告，不参与门禁 ---- */
  const gapReport = knownGaps.map((gap) => {
    const text = String(gap?.text ?? '')
    const shouldMatch = (Array.isArray(gap?.should_match) ? gap.should_match : []).map(String)
    const returned = rank(tokenize(text), rows, TOP_K).map((hit) => hit.id)
    const recovered = returned.some((id) => shouldMatch.includes(id))
    return {
      text,
      should_match: shouldMatch,
      returned,
      /* open = 当前仍未被词表覆盖（预期状态）；recovered = 已被覆盖，该提升为正式用例 */
      status: recovered ? 'recovered' : 'open',
      why: String(gap?.why ?? '')
    }
  })

  /* ---- 8. 门禁判定 ---- */
  const gateFailures = []
  if (metrics.recall_at_9 < MIN_RECALL_AT_9) {
    gateFailures.push(`recall@9 = ${fmt(metrics.recall_at_9)} < ${MIN_RECALL_AT_9}`)
  }
  if (metrics.false_positive_rate > MAX_FALSE_POSITIVE_RATE) {
    gateFailures.push(`false_positive_rate = ${fmt(metrics.false_positive_rate)} > ${MAX_FALSE_POSITIVE_RATE}`)
  }
  if (hotwordIssues.length > 0) {
    gateFailures.push(`热词表含 ${hotwordIssues.length} 个无效词：${hotwordIssues.join('；')}`)
  }

  const report = {
    ok: gateFailures.length === 0,
    generated_by: 'backend/scripts/eval_voice.mjs',
    deterministic: true,
    top_k: TOP_K,
    thresholds: { min_recall_at_9: MIN_RECALL_AT_9, max_false_positive_rate: MAX_FALSE_POSITIVE_RATE },
    corpus: {
      source: 'scripts/seed_search_text.mjs#EVAL_SEARCH_TEXT',
      rows: rows.length,
      created_at: EVAL_CREATED_AT
    },
    metrics,
    categories,
    hotwords: { total: hotwords.length, invalid: hotwordIssues, items: hotwordReport },
    known_gaps: gapReport,
    gate_failures: gateFailures,
    queries: results
  }

  /* ---- 9. 输出 ---- */
  if (JSON_MODE) {
    process.stdout.write(JSON.stringify(report, null, 2) + '\n')
  } else {
    const line = '─'.repeat(96)
    console.log(line)
    console.log(`语音检索离线评测 · 语料 ${rows.length} 条（e01..e20）· query ${metrics.total_queries} 条 · topK=${TOP_K}`)
    console.log(line)
    console.log(padCell('id', 5) + padCell('类别', 12) + padCell('判定', 8) + padCell('r@1', 7) + padCell('首条', 6) + 'query')
    console.log(line)
    for (const row of results) {
      const verdict = row.isPositive ? (row.hit ? '✓命中' : '✗漏检') : row.falsePositive ? '✗误报' : '✓空'
      console.log(
        padCell(row.id, 5) +
          padCell(row.category, 12) +
          padCell(verdict, 8) +
          padCell(row.isPositive ? fmt(row.recall_at_1) : '-', 7) +
          padCell(row.top ?? '-', 6) +
          padCell(row.text, 46)
      )
    }
    console.log(line)
    console.log(
      `recall@1=${fmt(metrics.recall_at_1)}  recall@5=${fmt(metrics.recall_at_5)}  recall@9=${fmt(metrics.recall_at_9)}  ` +
        `FPR=${fmt(metrics.false_positive_rate)}  empty_result_rate=${fmt(metrics.empty_result_rate)}`
    )
    console.log(
      `正例 ${metrics.positives} 条（命中 ${metrics.positive_hit_count}）· 真负例 ${metrics.negatives} 条（误报 ${metrics.false_positives} 条）` +
        ` · 平均耗时 ${metrics.avg_elapsed_ms.toFixed(3)}ms（仅展示，不参与判定）`
    )
    console.log(line)
    console.log('按类别：')
    for (const [category, stats] of Object.entries(categories)) {
      console.log(
        '  ' +
          padCell(category, 12) +
          padCell(`n=${stats.count}`, 8) +
          padCell(`r@1=${fmt(stats.recall_at_1)}`, 14) +
          padCell(`r@5=${fmt(stats.recall_at_5)}`, 14) +
          padCell(`r@9=${fmt(stats.recall_at_9)}`, 14) +
          (stats.negatives > 0 ? `FPR=${fmt(stats.false_positive_rate)}` : '') +
          (stats.misses.length ? `  漏检=${stats.misses.join(',')}` : '') +
          (stats.false_positive_ids.length ? `  误报=${stats.false_positive_ids.join(',')}` : '')
      )
    }
    console.log(line)
    console.log(`热词表：${hotwords.length} 条（仅评测/未来热词候选，未接入运行时）`)
    if (hotwordIssues.length > 0) {
      console.log(`  ✗ 无效词 ${hotwordIssues.length} 个：`)
      for (const issue of hotwordIssues) console.log(`    - ${issue}`)
    } else {
      console.log('  ✓ 全部词条 tokenize 后非空')
    }
    console.log(line)
    console.log('已知词表缺口（不参与门禁；属后续「热词 / 语义标签」需求）：')
    for (const gap of gapReport) {
      const mark = gap.status === 'recovered' ? '↑已恢复' : '·仍缺失'
      const target = gap.should_match.length ? gap.should_match.join('/') : '-'
      console.log(`  ${mark}  说「${gap.text}」应命中 ${target}；当前返回 ${gap.returned.length ? gap.returned.join(',') : '空'}`)
    }
    if (gapReport.some((gap) => gap.status === 'recovered')) {
      console.log('  提示：标 ↑ 的缺口已被词表覆盖，应提升为 queries 里的正式用例（否则能力提升不会进回归）')
    }
    console.log(line)
    console.log(
      report.ok
        ? `✓ 通过：recall@9 ${fmt(metrics.recall_at_9)} ≥ ${MIN_RECALL_AT_9}，FPR ${fmt(metrics.false_positive_rate)} ≤ ${MAX_FALSE_POSITIVE_RATE}`
        : `✗ 未通过：\n  - ${gateFailures.join('\n  - ')}`
    )
    console.log(line)
  }

  return report.ok ? 0 : 1
}

main()
  .then((code) => {
    /* 用 exitCode 而不是 process.exit()：让 stdout/stderr 在管道里也能完整 flush */
    process.exitCode = code
  })
  .catch((err) => {
    const isFatal = err instanceof FatalError
    const message = isFatal ? err.message : `未预期错误：${err && err.stack ? err.stack : String(err)}`
    if (JSON_MODE) {
      process.stdout.write(JSON.stringify({ ok: false, error: message }, null, 2) + '\n')
    }
    console.error(`[eval_voice] ${message}`)
    process.exitCode = isFatal ? err.code : 2
  })
