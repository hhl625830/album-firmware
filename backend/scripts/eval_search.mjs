#!/usr/bin/env node
/**
 * eval_search.mjs — P0-4 检索可信的数值评测（架构 §4）
 *
 * 用法：
 *   node scripts/eval_search.mjs --mode=replay   # 不连 DB/网络，喂 fixture 语料给 dist 纯函数
 *   node scripts/eval_search.mjs --mode=live     # 起 pglite + 真实库内 search_text
 *
 * 退出码（**2 与 1 必须分开**：跑不起来不能被读成不合格）：
 *   0 = 达标；1 = 指标未达标（含任一负样本返回非空）；2 = 环境/输入不可用。
 *
 * 当前仓库里的查询集是**未标注占位文件**：`queries=[]`、无标注人、corpus 门槛不足。
 * 本脚本会**exit 2**，不伪造 0 分、也不生成"看起来跑过"的报告。
 *
 * 可复现纪律（照抄 eval_voice.mjs）：
 *   1. replay 不联网、不连 DB，只 require dist 里的 tokenize/rank/query-intent；
 *   2. 不读墙钟参与判定（报告文件名用时间戳，指标不用）；
 *   3. 不用随机数、不抽样，逐条跑完全部 query；
 *   4. 查询集规范化 JSON 求 sha256 写死在 EXPECTED_QUERYSET_SHA256 —— 改一个字符就
 *      exit 2 并打印「查询集被改动」，防止"演示前临时删三道难题"。
 */
import { createRequire } from 'node:module'
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs'
import { createHash } from 'node:crypto'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const require = createRequire(import.meta.url)
const __dirname = path.dirname(fileURLToPath(import.meta.url))
const ROOT = path.resolve(__dirname, '..')
const REPO = path.resolve(ROOT, '..')
const FIXTURE = path.join(ROOT, 'test/fixtures/eval/search-querieset.v1.json')
const SCHEMA = path.join(ROOT, 'test/fixtures/eval/search-querieset.schema.json')
const REPORTS = path.resolve(REPO, 'docs/delivery/qa/v1.7/reports')

/** 对 `queries` 的规范化 JSON 求 hash：键顺序固定，空白/换行不影响 */
const EXPECTED_QUERYSET_SHA256 = '4f53cda18c2baa0c0354bb5f9a3ecbe5ed12ab4d8e11ba873c2f11161202b945'

const MIN_QUERIES = 30
const MIN_ANNOTATORS = 1
const MIN_TOTAL_ASSETS = 300
const MIN_HOUSEHOLDS = 3
const MIN_NEGATIVE = 8
const REQUIRED_KINDS = ['visual', 'time', 'place', 'time_place']
const TOP_K = 5
const TOP5_HIT_MIN = 0.8
const NEGATIVE_EMPTY_MIN = 0.95
/** 报告固定时刻：replay 时用它当 created_at，确保同一输入两次结果逐字节相同 */
const EVAL_CREATED_AT = '2026-12-13T00:00:00.000Z'

function unavailable(message) {
  console.error(`[eval_search] 输入/环境不可用（exit 2）：${message}`)
  process.exit(2)
}

function parseArgs(argv) {
  const modeArg = argv.find((a) => a.startsWith('--mode='))
  if (!modeArg) unavailable('缺少 --mode=replay|live')
  const mode = modeArg.slice('--mode='.length)
  if (mode !== 'replay' && mode !== 'live') unavailable(`--mode 只接受 replay|live，收到 ${mode}`)
  return mode
}

/** 只做结构门禁，不引第三方 JSON Schema 依赖（schema 文件是给人/工具读的规格） */
function validateShape(data) {
  if (!data || typeof data !== 'object' || Array.isArray(data)) unavailable('fixture 顶层必须是对象')
  for (const key of ['version', 'annotators', 'corpus', 'queries']) {
    if (!(key in data)) unavailable(`fixture 缺少必填字段 ${key}`)
  }
  if (typeof data.version !== 'string' || !data.version) unavailable('version 必须是非空字符串')
  if (!Array.isArray(data.annotators)) unavailable('annotators 必须是数组')
  if (!Array.isArray(data.queries)) unavailable('queries 必须是数组')
  const c = data.corpus
  if (!c || typeof c !== 'object' || Array.isArray(c)) unavailable('corpus 必须是对象')
  if (!Array.isArray(c.households)) unavailable('corpus.households 必须是数组')
  if (typeof c.total_assets !== 'number' || !Number.isInteger(c.total_assets)) {
    unavailable('corpus.total_assets 必须是整数')
  }
  if (c.items !== undefined && !Array.isArray(c.items)) unavailable('corpus.items 必须是数组')
  for (const q of data.queries) {
    if (!q || typeof q !== 'object') unavailable('query 条目必须是对象')
    for (const key of ['id', 'kind', 'text', 'expect']) {
      if (!(key in q)) unavailable(`query 缺少 ${key}`)
    }
    if (!q.expect || !Array.isArray(q.expect.asset_ids)) {
      unavailable(`query ${q.id} 的 expect.asset_ids 必须是数组`)
    }
    if (!['visual', 'time', 'place', 'time_place', 'negative'].includes(q.kind)) {
      unavailable(`query ${q.id} 的 kind 非法：${q.kind}`)
    }
  }
}

function canonicalQueries(queries) {
  return JSON.stringify(
    queries.map((q) => ({
      id: q.id,
      kind: q.kind,
      text: q.text,
      expect: { status: q.expect.status, asset_ids: q.expect.asset_ids },
      note: q.note || ''
    }))
  )
}

/** 门槛不足一律 exit 2 —— 绝不能把"没有数据"跑成 0 分的假红/假绿 */
function checkGates(data) {
  const problems = []
  if (data.annotators.length < MIN_ANNOTATORS) problems.push(`annotators ${data.annotators.length} < ${MIN_ANNOTATORS}`)
  if (data.queries.length < MIN_QUERIES) problems.push(`queries ${data.queries.length} < ${MIN_QUERIES}`)
  if (data.corpus.total_assets < MIN_TOTAL_ASSETS) {
    problems.push(`corpus.total_assets ${data.corpus.total_assets} < ${MIN_TOTAL_ASSETS}`)
  }
  if (data.corpus.households.length < MIN_HOUSEHOLDS) {
    problems.push(`corpus.households ${data.corpus.households.length} < ${MIN_HOUSEHOLDS}`)
  }
  for (const kind of REQUIRED_KINDS) {
    if (!data.queries.some((q) => q.kind === kind)) problems.push(`缺少 ${kind} 类查询`)
  }
  const negatives = data.queries.filter((q) => q.kind === 'negative').length
  if (negatives < MIN_NEGATIVE) problems.push(`negative ${negatives} < ${MIN_NEGATIVE}`)
  if (problems.length) unavailable('评测输入门槛不足：' + problems.join('；'))
}

function loadPureModules(mode) {
  const lexicalPath = path.join(ROOT, 'dist/search/lexical.js')
  const intentPath = path.join(ROOT, 'dist/search/query-intent.js')
  if (!existsSync(lexicalPath) || !existsSync(intentPath)) {
    unavailable('缺少 dist/search/lexical.js 或 query-intent.js —— 先跑 npm run build')
  }
  if (mode === 'live') {
    if (!existsSync(path.join(ROOT, 'dist/common/db.js'))) unavailable('缺少 dist/common/db.js')
    const provider = String(process.env.SEARCH_PROVIDER || 'mock').toLowerCase()
    if (provider === 'real' && !process.env.EMBEDDING_API_KEY && !process.env.AI_SERVICE_URL) {
      unavailable('live + SEARCH_PROVIDER=real 需要 EMBEDDING_API_KEY 或 AI_SERVICE_URL')
    }
  }
  return { lexical: require(lexicalPath), intent: require(intentPath) }
}

/** replay 用固定时刻；live 用库里的 created_at（都是事实，不是墙钟） */
function rowsForReplay(items) {
  return (items || []).map((item) => ({
    id: String(item.asset_id),
    created_at: EVAL_CREATED_AT,
    search_text: String(item.search_text || '')
  }))
}

async function rowsForLive() {
  const { Db, migrate } = require(path.join(ROOT, 'dist/common/db.js'))
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = process.env.EVAL_PGLITE_PATH || 'memory://'
  const db = await Db.open()
  try {
    await migrate(db)
    const rows = await db.query(
      `SELECT id, created_at, search_text FROM assets
        WHERE deleted_at IS NULL AND upload_status='verified' ORDER BY id`
    )
    return rows.map((r) => ({
      id: String(r.id),
      created_at: r.created_at,
      search_text: String(r.search_text || '')
    }))
  } finally {
    await db.close()
  }
}

async function main() {
  const mode = parseArgs(process.argv.slice(2))
  if (!existsSync(FIXTURE)) unavailable(`缺少查询集 ${FIXTURE}`)
  if (!existsSync(SCHEMA)) unavailable(`缺少 schema ${SCHEMA}`)

  let data
  try {
    data = JSON.parse(readFileSync(FIXTURE, 'utf8'))
  } catch (err) {
    unavailable(`fixture 不是合法 JSON：${err.message}`)
  }
  validateShape(data)

  const hash = createHash('sha256').update(canonicalQueries(data.queries)).digest('hex')
  if (hash !== EXPECTED_QUERYSET_SHA256) {
    console.error(`[eval_search] 查询集被改动：期望 sha256=${EXPECTED_QUERYSET_SHA256}，实际=${hash}`)
    console.error('改题必须同步更新脚本内的 EXPECTED_QUERYSET_SHA256（同一提交，供 review）。')
    process.exit(2)
  }

  checkGates(data)
  const { lexical, intent } = loadPureModules(mode)
  const rows = mode === 'replay' ? rowsForReplay(data.corpus.items) : await rowsForLive()

  const matrix = []
  for (const q of data.queries) {
    const tokens = lexical.tokenize(q.text)
    // query-intent 也过一遍：确保评测走的是线上同一套解析（纯函数，无副作用）
    intent.parseIntent(q.text, data.corpus.households.map((h) => ({
      name: '', city: String(h.id || ''), district: ''
    })))
    const hits = lexical.rank(tokens, rows, TOP_K)
    const ids = hits.map((h) => String(h.id))
    const expected = q.expect.asset_ids.map(String)
    const isNegative = q.kind === 'negative'
    const matched = isNegative ? ids.length === 0 : ids.some((id) => expected.includes(id))
    matrix.push({ id: q.id, kind: q.kind, text: q.text, expected, top5: ids, matched })
  }

  const positives = matrix.filter((m) => m.kind !== 'negative')
  const negatives = matrix.filter((m) => m.kind === 'negative')
  const hitCount = positives.filter((m) => m.matched).length
  const emptyCount = negatives.filter((m) => m.matched).length
  const top5Hit = positives.length ? hitCount / positives.length : 0
  const negativeEmpty = negatives.length ? emptyCount / negatives.length : 0
  const negativeViolations = negatives.filter((m) => !m.matched)

  const result = {
    generated_at: new Date().toISOString(),
    mode,
    version: data.version,
    querieset_sha256: hash,
    thresholds: { top5_hit: TOP5_HIT_MIN, negative_empty: NEGATIVE_EMPTY_MIN, top_k: TOP_K },
    metrics: {
      top5_hit: top5Hit,
      negative_empty: negativeEmpty,
      positive_count: positives.length,
      negative_count: negatives.length
    },
    negative_violations: negativeViolations.map((m) => ({ id: m.id, text: m.text, top5: m.top5 })),
    matrix,
    note: mode === 'replay'
      ? 'replay 只验分词/排序与意图解析的确定性，不验 VLM 打标质量，不能当产品结论。'
      : 'live 读真实库内 search_text；仍需人工复核负样本是否真的"本户确无"。'
  }

  mkdirSync(REPORTS, { recursive: true })
  const stamp = new Date().toISOString().replace(/[-:]/g, '').slice(0, 13)
  const base = `${stamp}-qs-${data.version}-${mode}`
  writeFileSync(path.join(REPORTS, base + '.json'), JSON.stringify(result, null, 2) + '\n')
  const lines = [
    `# 检索评测报告 · ${mode} · ${data.version}`,
    '',
    `- 查询集 sha256：\`${hash}\``,
    `- Top-5 命中率：${top5Hit.toFixed(3)}（门槛 ${TOP5_HIT_MIN}）`,
    `- 负样本空结果率：${negativeEmpty.toFixed(3)}（门槛 ${NEGATIVE_EMPTY_MIN}）`,
    `- 负样本返回非空：${negativeViolations.length} 条（硬闸：必须为 0）`,
    '',
    result.note,
    '',
    '| id | kind | query | 期望 | Top-5 | 判定 |',
    '|---|---|---|---|---|---|'
  ]
  for (const m of matrix) {
    lines.push(`| ${m.id} | ${m.kind} | ${m.text} | ${m.expected.join(',') || '空'} | ${m.top5.join(',') || '空'} | ${m.matched ? '通过' : '不通过'} |`)
  }
  writeFileSync(path.join(REPORTS, base + '.md'), lines.join('\n') + '\n')
  console.log(`[eval_search] 报告：${path.relative(REPO, path.join(REPORTS, base + '.md'))}`)

  const pass = top5Hit >= TOP5_HIT_MIN && negativeEmpty >= NEGATIVE_EMPTY_MIN && negativeViolations.length === 0
  console.log(
    `[eval_search] ${mode}: top5_hit=${top5Hit.toFixed(3)} negative_empty=${negativeEmpty.toFixed(3)} negative_violations=${negativeViolations.length} → ${pass ? 'PASS' : 'FAIL'}`
  )
  process.exit(pass ? 0 : 1)
}

main().catch((err) => {
  console.error('[eval_search] 运行异常（exit 2）：', err)
  process.exit(2)
})
