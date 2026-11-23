/**
 * seed_search_text.mjs — 评测集 20 张的 search_text 注入（PRD Q2 已拍板：架构冻结词表）
 *
 * 先 `npm run build`（本脚本从 dist/ 取 Db），再：
 *   node scripts/seed_search_text.mjs --household <uuid> [--dry-run] [--env-file <path>]
 *
 * 词表冻结在本文件 EVAL_SEARCH_TEXT（e01 海边/沙滩 … e08 火箭/发射 …），
 * QA 只需在 test/fixtures/eval20-assets.json 里填 eNN → asset_id 映射。
 * 脚本按 household_id + asset_id upsert，写 source='seed'、index_version='v1'。
 * 缺映射的 eNN 打 WARN 并跳过 —— **绝不静默**：评测集少一张，相关性判据就悄悄失真。
 */
import { createRequire } from 'node:module'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const require = createRequire(import.meta.url)
const __dirname = path.dirname(fileURLToPath(import.meta.url))
const ROOT = path.resolve(__dirname, '..')

/** 冻结的 20 条评测词表。改这里等于改评测口径，需 PM + QA 同步。 */
export const EVAL_SEARCH_TEXT = Object.freeze({
  e01: '海边 沙滩 海滩 海浪 度假 落日',
  e02: '猫咪 猫 小猫 宠物 沙发',
  e03: '孩子 小孩 儿童 公园 草地 风筝',
  e04: '火箭 发射 航天 太空 卫星 神舟',
  e05: '生日 蛋糕 蜡烛 聚会 庆祝 礼物',
  e06: '雪山 登山 滑雪 冬天 雪景',
  e07: '狗狗 小狗 宠物 草坪 散步',
  e08: '花朵 鲜花 花园 春天 花海',
  e09: '城市 夜景 灯光 高楼 街道',
  e10: '汽车 自驾 公路 旅行 车辆',
  e11: '咖啡 下午茶 甜点 杯子 饮品',
  e12: '夕阳 日落 晚霞 黄昏 海边',
  e13: '湖泊 湖水 划船 山水 倒影',
  e14: '跑步 运动 马拉松 健身 跑道',
  e15: '美食 餐厅 火锅 饭菜 餐桌',
  e16: '书本 阅读 图书馆 学习 书架',
  e17: '海边 礁石 浪花 游泳 夏日',
  e18: '猫咪 猫 窗台 阳光 午睡',
  e19: '孩子 小孩 亲子 玩耍 笑脸',
  e20: '烟花 节日 夜空 庆祝 春节'
})

const UUID_RE = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i

function parseArgs(argv) {
  const out = { household: '', dryRun: false, envFile: '' }
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i]
    if (a === '--dry-run') out.dryRun = true
    else if (a === '--household') out.household = String(argv[++i] || '')
    else if (a === '--env-file') out.envFile = String(argv[++i] || '')
    else if (a === '--help' || a === '-h') {
      console.log('用法: node scripts/seed_search_text.mjs --household <uuid> [--dry-run] [--env-file <path>]')
      process.exit(0)
    } else {
      console.warn(`[seed] 忽略未知参数：${a}`)
    }
  }
  return out
}

async function main() {
  const args = parseArgs(process.argv.slice(2))
  const fixturePath = path.join(ROOT, 'test', 'fixtures', 'eval20-assets.json')
  const mapping = require(fixturePath)

  const entries = Object.entries(EVAL_SEARCH_TEXT)
  const missing = []
  const planned = []
  for (const [code, text] of entries) {
    const assetId = String(mapping?.[code] || '').trim()
    if (!assetId || !UUID_RE.test(assetId)) {
      missing.push(code)
      continue
    }
    planned.push({ code, assetId, text })
  }

  console.log(`[seed] 词表 ${entries.length} 条，有效映射 ${planned.length} 条，缺映射 ${missing.length} 条`)
  if (missing.length) console.warn(`[seed] ⚠ 缺映射（已跳过，不会静默）：${missing.join(', ')}`)
  if (args.dryRun) {
    for (const p of planned) console.log(`[dry-run] ${p.code} ${p.assetId} ← ${p.text}`)
    console.log('[seed] --dry-run：未写库')
    return
  }

  if (!UUID_RE.test(args.household)) {
    console.error('[seed] 必须提供合法 --household <uuid>（或加 --dry-run 只预演）')
    process.exit(2)
  }

  if (args.envFile) require('dotenv').config({ path: args.envFile })
  else require('dotenv').config({ path: path.join(ROOT, '.env') })

  const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
  const db = await Db.open()
  let upserted = 0
  let skipped = 0
  try {
    for (const p of planned) {
      // 先确认归属：FK 只保证资产存在，不保证属于这个户 —— 跨户种子是串户的入口
      const asset = await db.one(
        'SELECT household_id FROM assets WHERE id = $1 AND deleted_at IS NULL',
        [p.assetId]
      )
      if (!asset || String(asset.household_id).toLowerCase() !== args.household.toLowerCase()) {
        console.warn(`[seed] ⚠ ${p.code} 资产不属于户 ${args.household}，跳过：${p.assetId}`)
        skipped++
        continue
      }
      await db.query(
        `INSERT INTO asset_index
           (asset_id, household_id, search_text, source, index_version, updated_at)
         VALUES ($1, $2, $3, 'seed', 'v1', now())
         ON CONFLICT (asset_id) DO UPDATE SET
           household_id  = EXCLUDED.household_id,
           search_text   = EXCLUDED.search_text,
           source        = 'seed',
           index_version = 'v1',
           updated_at    = now()`,
        [p.assetId, args.household, p.text]
      )
      upserted++
    }
  } finally {
    await db.close()
  }
  console.log(`[seed] 完成：upsert=${upserted} skipped=${skipped} missing=${missing.length}`)
  if (upserted + skipped + missing.length !== entries.length) {
    console.error('[seed] 计数不闭合，请检查词表与映射文件')
    process.exit(1)
  }
}

/**
 * ESM 入口守卫：只有「直接 node 本文件」时才跑 main()。
 *
 * 为什么需要它：EVAL_SEARCH_TEXT 是评测口径的**唯一来源**（scripts/eval_voice.mjs
 * 要复用同一份 20 条词表）。而 ESM 模块只要被 import 就会执行顶层代码，没有这个
 * 守卫，任何 `import('./seed_search_text.mjs')` 都会顺手跑一遍写库脚本并以 exit 2
 * 收场 —— 于是「复用词表」被迫退化成「复制粘贴第二份」，两份词表迟早会漂移。
 * 守卫不改变脚本自身行为：`node scripts/seed_search_text.mjs --household ...` 仍然照旧执行。
 */
function isDirectRun() {
  const argv1 = process.argv[1]
  if (!argv1) return false
  try {
    return path.resolve(argv1) === fileURLToPath(import.meta.url)
  } catch {
    return false
  }
}

if (isDirectRun()) {
  main().catch((err) => {
    console.error('[seed] 失败：', err)
    process.exit(1)
  })
}
