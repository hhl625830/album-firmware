/**
 * calibrate_slideshow.mjs — SLIDESHOW_INTERVAL_MS 真机标定工具（G07 收口，不虚构数值）
 *
 * 职责：把 QA 在真机上逐项实测的候选间隔记录，转成一份可复核的报告 +
 * 写回 slideshow.h 的片段。**工具绝不替填观测结果，也绝不自动改固件常量**：
 * 可及性是真人判断，工具只做机械校验与筛选，数值全部来自真实观测。
 *
 * 三项判据（每个候选间隔都要在真机实测，null = 未测，工具拒绝给建议）：
 *   readable             长辈在该间隔内来得及看清/读完一张照片
 *   manual_not_overridden 点选/翻页后，自动换图没有覆盖用户刚选的画面
 *   offline_continues    断网状态下本地轮播不中断
 *
 * 建议规则（透明、机械）：取三项全通过的候选间隔的中位数，避开过短/过长极端；
 * 这是从真实观测推导的参考值，最终由 QA 结合机型与长辈试用拍板，工具不编造可及性。
 *
 * 子命令：
 *   report <record.json>  校验记录完整性 → 出报告 + 写回片段
 *   --self-test           用合成样例验证工具逻辑（非标定结论）
 *
 * 运行：node firmware/test/calibrate_slideshow.mjs report firmware/test/fixtures/slideshow-eval.example.json
 */
import fs from 'node:fs'
import path from 'node:path'

const HERE = path.resolve(import.meta.dirname)
const MIN_MS = 1000
const MAX_MS = 600000
const CRITERIA = ['readable', 'manual_not_overridden', 'offline_continues']
const DATE_RE = /^\d{4}-\d{2}-\d{2}$/

function loadRecord(file) {
  const abs = path.resolve(file)
  if (!fs.existsSync(abs)) throw new Error(`记录文件不存在：${abs}`)
  let doc
  try {
    doc = JSON.parse(fs.readFileSync(abs, 'utf8'))
  } catch (e) {
    throw new Error(`不是合法 JSON：${e.message}`)
  }
  if (!doc || typeof doc !== 'object') throw new Error('顶层必须是对象')
  if (typeof doc.device_model !== 'string' || !doc.device_model.trim() || /待|todo|xxx/i.test(doc.device_model)) {
    throw new Error('device_model 必须填真实机型（不允许占位）')
  }
  if (!DATE_RE.test(String(doc.calibrated_at || ''))) throw new Error('calibrated_at 格式 YYYY-MM-DD')
  if (!Array.isArray(doc.candidates) || !doc.candidates.length) throw new Error('candidates 必须是非空数组')

  const problems = []
  const cleaned = doc.candidates.map((c, i) => {
    const ms = c && c.interval_ms
    if (!Number.isInteger(ms) || ms < MIN_MS || ms > MAX_MS) {
      problems.push(`候选#${i}: interval_ms 必须是 ${MIN_MS}..${MAX_MS} 的整数`)
    }
    for (const k of CRITERIA) {
      if (typeof (c && c[k]) !== 'boolean') {
        problems.push(`候选#${i}: ${k} 必须是 true/false（未测留 null 会被拒绝，工具不替填）`)
      }
    }
    return { interval_ms: ms, ...Object.fromEntries(CRITERIA.map((k) => [k, c && c[k]])) }
  })
  // 候选间隔去重后重复值无意义，直接拒绝，避免加权偏差
  const seen = new Set()
  for (const c of cleaned) {
    if (seen.has(c.interval_ms)) problems.push(`候选间隔 ${c.interval_ms} 重复`)
    seen.add(c.interval_ms)
  }
  if (problems.length) throw new Error(`记录不完整/不合法（${problems.length} 项）：\n  ${problems.slice(0, 12).join('\n  ')}`)
  return { device_model: doc.device_model.trim(), calibrated_at: doc.calibrated_at, tester: (doc.tester || '').trim(), candidates: cleaned }
}

/** 核心：三项全通过的候选中取中位数；无通过则拒绝。纯函数，便于 self-test。 */
export function recommendInterval(candidates) {
  const passed = candidates
    .filter((c) => CRITERIA.every((k) => c[k] === true))
    .map((c) => c.interval_ms)
    .sort((a, b) => a - b)
  if (!passed.length) return null
  const mid = Math.floor(passed.length / 2)
  const value = passed.length % 2 ? passed[mid] : Math.round((passed[mid - 1] + passed[mid]) / 2)
  return { value, passed, rejected: candidates.filter((c) => !CRITERIA.every((k) => c[k] === true)).map((c) => c.interval_ms) }
}

function buildReport(rec, rec2) {
  const lines = []
  lines.push(`机型：${rec.device_model}`)
  lines.push(`标定日期：${rec.calibrated_at}`)
  lines.push(`实测人：${rec.tester || '（未填）'}`)
  lines.push('')
  lines.push('【真机观测记录】（来自人工填写，工具不替填）')
  lines.push('  间隔ms   | 来得及看清 | 手动不覆盖 | 断网续播 | 结论')
  for (const c of [...rec.candidates].sort((a, b) => a.interval_ms - b.interval_ms)) {
    const y = (v) => (v ? '是' : '否')
    const pass = CRITERIA.every((k) => c[k] === true)
    lines.push(`  ${String(c.interval_ms).padStart(7)} | ${y(c.readable).padStart(10)} | ${y(c.manual_not_overridden).padStart(10)} | ${y(c.offline_continues).padStart(8)} | ${pass ? '通过' : '不通过'}`)
  }
  lines.push('')
  if (!rec2) {
    lines.push('【结论】没有任何候选间隔三项全通过。')
    lines.push('  拒绝给建议值：请排查手动覆盖/断网中断等真机问题或补测更长/更短候选后重跑。G07 保持未关闭。')
    return lines.join('\n')
  }
  lines.push('【结论】三项全通过的候选间隔（ms）：' + rec2.passed.join(', '))
  lines.push(`  中位数参考值：${rec2.value} ms（机械推导，避开过短/过长极端）。`)
  lines.push(`  未通过候选：${rec2.rejected.length ? rec2.rejected.join(', ') + ' ms' : '无'}`)
  lines.push('  该值为真实观测的机械参考，最终由 QA 结合长辈试用与机型拍板；工具不编造可及性判断。')
  lines.push('')
  lines.push('【写回片段】人工确认后，粘贴到 firmware/components/app_photo/include/slideshow.h：')
  lines.push('  ---- 以下为建议文本，工具不自动写入 ----')
  lines.push(`  #define SLIDESHOW_INTERVAL_MS  ${rec2.value}U  /* G07 已标定：${rec.device_model}，${rec.calibrated_at}；三项全通过候选中位数 */`)
  lines.push('  ---- 结束 ----')
  lines.push('')
  lines.push('写回后请复跑：bash firmware/test/host/run.sh（t_slideshow 必须零回归）；')
  lines.push('并确认云端 display_config.slideshow.interval_ms 仍为 0（走固件值），如需云端覆盖另行标定。')
  return lines.join('\n')
}

function selfTest() {
  const c = (ms, a, b, d) => ({ interval_ms: ms, readable: a, manual_not_overridden: b, offline_continues: d })
  const r1 = recommendInterval([c(15000, true, true, true), c(30000, true, true, true), c(60000, true, true, true)])
  if (!r1 || r1.value !== 30000) throw new Error(`self-test 失败：三候选全通过应取中位数 30000，实际 ${JSON.stringify(r1)}`)
  const r2 = recommendInterval([c(15000, true, true, true), c(30000, true, true, false)])
  if (!r2 || r2.value !== 15000 || r2.rejected.length !== 1) throw new Error(`self-test 失败：应只取通过项 15000 并列出 1 个未通过`)
  const r3 = recommendInterval([c(15000, true, false, true), c(30000, false, true, true)])
  if (r3 !== null) throw new Error('self-test 失败：无候选三项全通过必须拒绝给值')
  const r4 = recommendInterval([c(15000, true, true, true), c(45000, true, true, true), c(60000, true, true, true), c(90000, true, true, true)])
  if (!r4 || r4.value !== 52500) throw new Error(`self-test 失败：偶数个候选应取中间两值平均 52500，实际 ${JSON.stringify(r4)}`)
  console.log('self-test PASS：奇数/偶数中位数 / 剔除未通过 / 无通过拒绝（合成样例，非标定结论）')
}

function main() {
  const [cmd, a] = process.argv.slice(2)
  if (cmd === '--self-test' || cmd === 'selftest') return selfTest()
  if (cmd === 'report') {
    if (!a) throw new Error('用法：calibrate_slideshow.mjs report <record.json>')
    const rec = loadRecord(a)
    console.log(buildReport(rec, recommendInterval(rec.candidates)))
    return
  }
  console.error('用法：node firmware/test/calibrate_slideshow.mjs report <record.json> | --self-test')
  process.exit(2)
}

try {
  main()
} catch (e) {
  console.error(`标定失败：${e.message}`)
  process.exit(1)
}
