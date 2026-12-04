/**
 * calibrate_phash.mjs — T05 感知哈希阈值标定工具（G07 收口，不虚构数值）
 *
 * 职责：把「人工标注好的成对比对结果」转成一份可复核的距离分布报告 +
 * 保守阈值建议 + phash.config.ts 写回片段。**绝不自动改配置文件**：
 * 数值必须由真实家庭照片评测集得出，工具只负责算得准、算得保守、留得下来源。
 *
 * 阈值原则（与 G05「不误删」一致）：在保证「标注为 distinct 的负样本零误判」
 * （FPR=0）的前提下，取能覆盖正样本的最小阈值。若两类距离不可分
 * （最大正样本距离 > 最小负样本距离 - 1），工具拒绝给推荐值，并要求扩充评测集。
 *
 * 三个子命令：
 *   report  <pairs.json>            读标注集，输出分布 + 阈值扫描 + 建议 + 写回片段
 *   export  <household_id> [out.json]   从 DB 导出本户带 hash 资产清单，供人工配对标注
 *   --self-test                      用确定性合成样例验证算法本身（非标定结论）
 *
 * 依赖 dist/dedup/phash.js（汉明距离唯一真相）；先 npm run build。
 * 运行：node scripts/calibrate_phash.mjs report test/fixtures/phash-eval.example.json
 */
import { createRequire } from 'node:module'
import fs from 'node:fs'
import path from 'node:path'

const require = createRequire(import.meta.url)
const ROOT = path.resolve(import.meta.dirname, '..')
const DIST_PHASH = path.join(ROOT, 'dist', 'dedup', 'phash.js')

if (!fs.existsSync(DIST_PHASH)) {
  console.error('缺少 dist/dedup/phash.js，请先 cd backend && npm run build')
  process.exit(2)
}
const { normalizePhash, hammingDistance } = require(DIST_PHASH)

const DATE_RE = /^\d{4}-\d{2}-\d{2}$/

/** 读标注集；结构错误一律显式报错，不静默吞掉坏样本 */
function loadPairs(file) {
  const abs = path.resolve(file)
  if (!fs.existsSync(abs)) throw new Error(`评测集文件不存在：${abs}`)
  let doc
  try {
    doc = JSON.parse(fs.readFileSync(abs, 'utf8'))
  } catch (e) {
    throw new Error(`评测集不是合法 JSON：${e.message}`)
  }
  if (!doc || typeof doc !== 'object') throw new Error('评测集顶层必须是对象')
  if (typeof doc.eval_set !== 'string' || !doc.eval_set.trim()) throw new Error('缺 eval_set（评测集名称）')
  if (!DATE_RE.test(String(doc.calibrated_at || ''))) throw new Error('缺 calibrated_at，格式 YYYY-MM-DD')
  if (!Array.isArray(doc.pairs) || doc.pairs.length === 0) throw new Error('pairs 必须是非空数组')

  const positives = []
  const negatives = []
  const bad = []
  doc.pairs.forEach((p, i) => {
    const a = normalizePhash(p && p.a)
    const b = normalizePhash(p && p.b)
    const label = p && p.label
    if (!a || !b || (label !== 'duplicate' && label !== 'distinct')) {
      bad.push(`#${i}: a/b 必须是 16 位 hex，label 必须是 duplicate|distinct`)
      return
    }
    const d = hammingDistance(a, b)
    const item = { d, a, b, category: (p.category || '').trim() || 'default', note: (p.note || '').trim() }
    ;(label === 'duplicate' ? positives : negatives).push(item)
  })
  if (bad.length) throw new Error(`评测集含 ${bad.length} 条非法样本：\n  ${bad.slice(0, 10).join('\n  ')}`)
  if (!positives.length) throw new Error('评测集没有 duplicate 正样本，无法标定')
  if (!negatives.length) throw new Error('评测集没有 distinct 负样本，无法保证不误删')
  return { eval_set: doc.eval_set.trim(), calibrated_at: doc.calibrated_at, positives, negatives }
}

function dist(arr) {
  const xs = arr.map((x) => x.d).sort((a, b) => a - b)
  const sum = xs.reduce((s, x) => s + x, 0)
  const q = (p) => xs[Math.min(xs.length - 1, Math.floor(p * (xs.length - 1)))]
  return { min: xs[0], max: xs[xs.length - 1], mean: sum / xs.length, median: q(0.5), p90: q(0.9), n: xs.length }
}

/** 核心：保守阈值。返回 null 表示两类不可分，拒绝给值。 */
export function recommendThreshold(positives, negatives) {
  const posMax = Math.max(...positives.map((x) => x.d))
  const negMin = Math.min(...negatives.map((x) => x.d))
  // FPR=0 的最大安全阈值：比最小负样本距离小 1。负样本最小为 0 时无安全空间。
  const safeMax = negMin - 1
  if (safeMax < 0 || posMax > safeMax) return null
  const recall = positives.filter((x) => x.d <= posMax).length / positives.length
  return { threshold: posMax, posMax, negMin, safeMax, recall, fpr: 0 }
}

function fmt(n) { return Number.isInteger(n) ? String(n) : n.toFixed(2) }

function buildReport(set, rec) {
  const pd = dist(set.positives)
  const nd = dist(set.negatives)
  const lines = []
  lines.push(`评测集：${set.eval_set}`)
  lines.push(`标定日期：${set.calibrated_at}`)
  lines.push(`样本：正样本(duplicate) ${pd.n} 对，负样本(distinct) ${nd.n} 对，共 ${pd.n + nd.n} 对`)
  lines.push('')
  lines.push('【距离分布】（64bit dHash 汉明距离，0..64）')
  lines.push(`  正样本(应判重复)  min=${fmt(pd.min)} median=${fmt(pd.median)} p90=${fmt(pd.p90)} max=${fmt(pd.max)} mean=${fmt(pd.mean)}`)
  lines.push(`  负样本(应判不同)  min=${fmt(nd.min)} median=${fmt(nd.median)} p90=${fmt(nd.p90)} max=${fmt(nd.max)} mean=${fmt(nd.mean)}`)
  const byCat = new Map()
  set.positives.forEach((x) => {
    const g = byCat.get(x.category) || []
    g.push(x.d)
    byCat.set(x.category, g)
  })
  if (byCat.size > 1) {
    lines.push('  正样本按类别：')
    for (const [cat, xs] of [...byCat].sort((a, b) => a[0].localeCompare(b[0]))) {
      lines.push(`    ${cat}: n=${xs.length} min=${Math.min(...xs)} max=${Math.max(...xs)}`)
    }
  }
  lines.push('')
  lines.push('【阈值扫描】t=距离≤t判为重复；recall=正样本命中率，FPR=负样本误判率')
  lines.push('   t | recall  | FPR     | 判定')
  const maxT = Math.min(64, Math.max(pd.max, nd.min) + 2)
  for (let t = 0; t <= maxT; t++) {
    const tp = set.positives.filter((x) => x.d <= t).length
    const fp = set.negatives.filter((x) => x.d <= t).length
    const recall = tp / pd.n
    const fpr = fp / nd.n
    const mark = rec && t === rec.threshold ? ' <= 建议' : ''
    lines.push(`  ${String(t).padStart(2)} | ${(recall * 100).toFixed(0).padStart(5)}%  | ${(fpr * 100).toFixed(0).padStart(5)}%  |${mark}`)
  }
  lines.push('')
  if (!rec) {
    lines.push('【结论】两类距离不可分（存在正样本距离 > 负样本最小距离 - 1）。')
    lines.push('  拒绝推荐阈值：任何阈值都会误删或漏报，请扩充真实评测集后重跑。G07 保持未关闭。')
    return lines.join('\n')
  }
  lines.push('【结论】保守阈值推荐（优先不误删）')
  lines.push(`  建议 HAMMING_THRESHOLD = ${rec.threshold}`)
  lines.push(`  依据：正样本最大距离=${rec.posMax}，负样本最小距离=${rec.negMin}；`)
  lines.push(`        阈值=${rec.threshold} 时负样本零误判(FPR=0)，正样本召回=${(rec.recall * 100).toFixed(0)}%。`)
  lines.push(`  安全上界=${rec.safeMax}（再大就会误判负样本）。`)
  lines.push('')
  lines.push('【写回片段】人工核对报告后，粘贴到 backend/src/dedup/phash.config.ts：')
  lines.push('  ---- 以下为建议文本，工具不自动写入 ----')
  lines.push(`  export const HAMMING_THRESHOLD = ${rec.threshold}`)
  lines.push('  export const PHASH_CONFIG = Object.freeze({')
  lines.push('    bits: DHASH_BITS,')
  lines.push('    threshold: HAMMING_THRESHOLD,')
  lines.push('    calibrated: true,')
  lines.push(`    source: '${set.eval_set}；正样本${pd.n}对/负样本${nd.n}对；FPR=0 recall=${(rec.recall * 100).toFixed(0)}%',`)
  lines.push(`    calibrated_at: '${set.calibrated_at}'`)
  lines.push('  })')
  lines.push('  ---- 结束 ----')
  lines.push('')
  lines.push('写回后请复跑：cd backend && npm test（dedup.mjs + dedup-e2e.mjs 必须零回归）。')
  return lines.join('\n')
}

/** 从 DB 导出本户带 hash 资产清单，供人工挑选配对（SQL 与 dedup.service 同构，恒带 household_id） */
async function exportHashes(householdId, outFile) {
  if (!/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(householdId)) {
    throw new Error('household_id 必须是 UUID')
  }
  const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
  const db = await Db.open()
  try {
    const rows = await db.withHousehold(householdId, async (q) => q(
      `SELECT id, perceptual_hash, bytes, captured_at, created_at
         FROM assets
        WHERE household_id = $1
          AND deleted_at IS NULL
          AND upload_status = 'verified'
          AND perceptual_hash IS NOT NULL
        ORDER BY id`,
      [householdId]
    ))
    const payload = {
      household_id: householdId,
      exported_at: new Date().toISOString(),
      note: '人工配对标注：把 genuinely 相同的照片组成 duplicate 对，不同照片组成 distinct 对；a/b 填下方 hash。',
      assets: rows.map((r) => ({ id: r.id, hash: r.perceptual_hash, bytes: Number(r.bytes) || 0 }))
    }
    const dest = path.resolve(outFile || `phash-assets-${householdId}.json`)
    fs.writeFileSync(dest, JSON.stringify(payload, null, 2) + '\n')
    console.log(`已导出 ${rows.length} 条带 hash 资产 → ${dest}`)
    console.log('标注成 pairs.json 后运行：node scripts/calibrate_phash.mjs report <pairs.json>')
  } finally {
    await db.close()
  }
}

/** 合成样例自检：验证算法正确性，数字仅用于测工具，不是标定结论 */
function selfTest() {
  const posA = [
    { d: hammingDistance('0000000000000000', '0000000000000000') },
    { d: hammingDistance('0000000000000000', '0000000000000001') },
    { d: hammingDistance('0000000000000000', '0000000000000003') }
  ]
  const negA = [
    { d: hammingDistance('0000000000000000', '00000000000000ff') },
    { d: hammingDistance('0000000000000000', 'ffffffffffffffff') }
  ]
  const r1 = recommendThreshold(posA, negA)
  if (!r1 || r1.threshold !== 2 || r1.fpr !== 0 || r1.recall !== 1) {
    throw new Error(`self-test 失败：可分场景应推荐 t=2 recall=1 FPR=0，实际 ${JSON.stringify(r1)}`)
  }
  const posB = [{ d: 10 }, { d: 15 }]
  const negB = [{ d: 5 }, { d: 20 }]
  if (recommendThreshold(posB, negB) !== null) {
    throw new Error('self-test 失败：不可分场景必须拒绝给阈值')
  }
  const negC = [{ d: 0 }]
  if (recommendThreshold([{ d: 0 }], negC) !== null) {
    throw new Error('self-test 失败：负样本最小距离为 0 时无安全阈值，必须拒绝')
  }
  if (hammingDistance('ffffffffffffffff', '0000000000000000') !== 64) {
    throw new Error('self-test 失败：汉明距离未复用唯一真相')
  }
  console.log('self-test PASS：可分推荐 / 不可分拒绝 / 零下界拒绝 / 距离唯一真相（合成样例，非标定结论）')
}

async function main() {
  const [cmd, a, b] = process.argv.slice(2)
  if (cmd === '--self-test' || cmd === 'selftest') return selfTest()
  if (cmd === 'report') {
    if (!a) throw new Error('用法：calibrate_phash.mjs report <pairs.json>')
    const set = loadPairs(a)
    console.log(buildReport(set, recommendThreshold(set.positives, set.negatives)))
    return
  }
  if (cmd === 'export') {
    if (!a) throw new Error('用法：calibrate_phash.mjs export <household_id> [out.json]')
    return exportHashes(a, b)
  }
  console.error('用法：node scripts/calibrate_phash.mjs report <pairs.json> | export <household_id> [out.json] | --self-test')
  process.exit(2)
}

main().catch((e) => {
  console.error(`标定失败：${e.message}`)
  process.exit(1)
})
