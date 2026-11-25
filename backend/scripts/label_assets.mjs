/**
 * label_assets.mjs — 存量资产批量补语义标签（caption / tags → asset_index.search_text）
 *
 * 为什么必须有这个脚本：deduped 分支（upload.service 命中同 sha 已 verified）压根不发
 * upload_id、也不走 confirm，所以「已经传完的老照片」没法靠接口补标签。
 * 存量数据只能走这里，且**必须**和接口用同一份校验 —— 因此 require dist 里的
 * buildSearchText，绝不在这里写第二份 trim/限长逻辑。
 *
 * 先 `npm run build`（脚本从 dist/ 取 Db 与 buildSearchText），再：
 *   node scripts/label_assets.mjs --household <uuid> --file <json> [--dry-run] [--env-file <path>]
 *
 * 输入 JSON：
 *   { "assets": [ { "asset_id": "uuid", "caption": "...", "tags": ["...", "..."] } ] }
 *
 * 落库口径：只写 search_text / source='pipeline' / label_source='manual' /
 * index_version='v1' / updated_at，**mock 档不碰** embedding 与 assets.index_status
 * （那是 indexer 与 /reindex 的地盘；real 档按既有口径清向量 + requeue）。
 * user/manual 锁定态一律跳过，计入 locked。
 *
 * 计数闭合：total === upserted + skipped + invalid + locked，不闭合就 exit(1)。
 * 「安静地少写几张」比脚本崩掉更危险：评测集少一张，相关性结论就悄悄失真。
 */
import { createRequire } from 'node:module'
import fs from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const require = createRequire(import.meta.url)
const __dirname = path.dirname(fileURLToPath(import.meta.url))
const ROOT = path.resolve(__dirname, '..')

const UUID_RE = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i

function parseArgs(argv) {
  const out = { household: '', file: '', dryRun: false, envFile: '' }
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i]
    if (a === '--dry-run') out.dryRun = true
    else if (a === '--household') out.household = String(argv[++i] || '')
    else if (a === '--file') out.file = String(argv[++i] || '')
    else if (a === '--env-file') out.envFile = String(argv[++i] || '')
    else if (a === '--help' || a === '-h') {
      console.log(
        '用法: node scripts/label_assets.mjs --household <uuid> --file <json> [--dry-run] [--env-file <path>]'
      )
      process.exit(0)
    } else {
      console.warn(`[label] 忽略未知参数：${a}`)
    }
  }
  return out
}

/** 读 JSON 文件并取出 assets 数组；文件本身的错误直接退出（不是「某一条脏」） */
function readEntries(file) {
  if (!file) {
    console.error('[label] 必须提供 --file <json>')
    process.exit(2)
  }
  const abs = path.isAbsolute(file) ? file : path.resolve(process.cwd(), file)
  if (!fs.existsSync(abs)) {
    console.error(`[label] 文件不存在：${abs}`)
    process.exit(2)
  }
  let doc
  try {
    doc = JSON.parse(fs.readFileSync(abs, 'utf8'))
  } catch (err) {
    console.error(`[label] JSON 解析失败：${err?.message || err}`)
    process.exit(2)
  }
  const entries = doc?.assets
  if (!Array.isArray(entries)) {
    console.error('[label] 文件格式必须是 { "assets": [ ... ] }')
    process.exit(2)
  }
  return entries
}

/**
 * 与 confirm 同形的守卫式 upsert（设计 §4.4）：
 *   - source 固定 'pipeline'（写入通道），label_source 固定 'manual'（文字作者）；
 *   - 与 VLM 回写完全一致的 CASE 守卫：user/manual 锁定态绝不覆盖，auto/vlm 可覆盖；
 *   - WHERE asset_index.household_id = $2 是第二道跨户锁。
 * 命中锁定的条目在 JS 侧先计 locked 并跳过（见主循环），SQL 守卫是第二道保险。
 */
const UPSERT_SQL = `INSERT INTO asset_index
   (asset_id, household_id, search_text, source, label_source, index_version, updated_at)
 VALUES ($1, $2, $3, 'pipeline', 'manual', 'v1', now())
 ON CONFLICT (asset_id) DO UPDATE SET
   search_text  = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN EXCLUDED.search_text ELSE asset_index.search_text END,
   source       = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN 'pipeline' ELSE asset_index.source END,
   label_source = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN 'manual' ELSE asset_index.label_source END,
   updated_at   = CASE WHEN asset_index.label_source IN ('auto','vlm') THEN now() ELSE asset_index.updated_at END
 WHERE asset_index.household_id = $2`

/** 归属 + 锁定态一次查清：资产必须同户未删；用户/人工标签进 locked 不被动。 */
const OWNER_SQL = `SELECT ai.label_source, j.skipped_reason
   FROM assets a
   LEFT JOIN asset_index ai ON ai.asset_id = a.id AND ai.household_id = a.household_id
   LEFT JOIN label_jobs j ON j.asset_id = a.id AND j.household_id = a.household_id
  WHERE a.id = $1 AND a.household_id = $2 AND a.deleted_at IS NULL`

/*
 * real 模式必须把资产重新入队，否则向量停留在旧文本：
 * confirm 路径由 UPDATE assets 顺带置 queued，脚本路径没有那句话。
 * mock 模式不能置 queued —— 检索只认 ready，置了会让照片从结果里消失。
 * 清 embedding 与 /reindex 同口径：换文本后旧向量不再可信。
 */
const REQUEUE_ASSET_SQL = `UPDATE assets SET index_status = 'queued'
  WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL AND index_status IN ('ready', 'failed')`
const CLEAR_EMBEDDING_SQL = `UPDATE asset_index SET embedding = NULL, updated_at = now()
  WHERE asset_id = $1 AND household_id = $2 AND label_source = 'manual'`

async function main() {
  const args = parseArgs(process.argv.slice(2))
  const entries = readEntries(args.file)

  if (!UUID_RE.test(args.household)) {
    console.error('[label] 必须提供合法 --household <uuid>（资产归属只认这个户）')
    process.exit(2)
  }

  /* 先做纯校验（不碰库）：类型/长度错误在这里就能一网打尽，且与接口同一份实现。 */
  const { buildSearchText } = require(path.join(ROOT, 'dist', 'search', 'label-text.js'))

  const planned = []
  let invalid = 0
  let skipped = 0

  for (const [idx, entry] of entries.entries()) {
    const assetId = String(entry?.asset_id || '').trim()
    if (!UUID_RE.test(assetId)) {
      console.warn(`[label] ⚠ 第 ${idx + 1} 条 asset_id 不是 uuid，跳过：${JSON.stringify(entry?.asset_id)}`)
      invalid++
      continue
    }
    let label = null
    try {
      label = buildSearchText(entry?.caption, entry?.tags)
    } catch (err) {
      // 校验失败（类型/超长控制字符以外的硬错误）：记为 invalid，不中断整批
      console.warn(`[label] ⚠ ${assetId} 标签不合法，跳过：${err?.message || err}`)
      invalid++
      continue
    }
    if (!label) {
      console.warn(`[label] ⚠ ${assetId} 没有任何有效标签（caption/tags 全空），跳过`)
      invalid++
      continue
    }
    planned.push({ assetId, label })
  }

  console.log(
    `[label] 条目 ${entries.length} 条：待写 ${planned.length} 条，非法 ${invalid} 条，户 ${args.household}`
  )

  /*
   * --dry-run 的纪律：不连库（与 seed_search_text.mjs 一致，CI 里没有 PG 也能预演）。
   * 它验证的是「输入能否被同一份 buildSearchText 接受」，归属校验放真实跑批里做：
   * 归属得查库，而预演的意义恰恰是不依赖库。
   */
  if (args.dryRun) {
    for (const p of planned) console.log(`[dry-run] ${p.assetId} ← ${p.label.text}`)
    console.log(
      `[label] --dry-run：未写库（将写 ${planned.length} / 非法 ${invalid} / 共 ${entries.length}）`
    )
    return
  }

  if (args.envFile) require('dotenv').config({ path: args.envFile })
  else require('dotenv').config({ path: path.join(ROOT, '.env') })

  const { Db } = require(path.join(ROOT, 'dist', 'common', 'db.js'))
  const db = await Db.open()
  const indexMode = String(process.env.INDEX_MODE || 'mock').trim().toLowerCase()
  let upserted = 0
  let requeued = 0
  let locked = 0
  try {
    for (const p of planned) {
      /*
       * 先确认归属再写。asset_index 的 FK 只保证「资产存在」，不保证「属于这个户」——
       * 不校验就直接 upsert，等于给了脚本一个把 A 户标签写进 B 户索引的入口（串户）。
       * deleted_at IS NULL 同理：已删资产不该再出现在检索里。
       */
      const owner = await db.one(OWNER_SQL, [p.assetId, args.household])
      if (!owner) {
        console.warn(`[label] ⚠ 资产不属于户 ${args.household}（或已删除），跳过：${p.assetId}`)
        skipped++
        continue
      }
      /*
       * 用户手填 / 人工补的文字绝不被动：label_jobs.skipped_reason='user_label'
       * 说明 worker 曾因用户标签跳过这条；asset_index.label_source 是锁定态同理。
       */
      if (
        owner.skipped_reason === 'user_label' ||
        owner.label_source === 'user' ||
        owner.label_source === 'manual'
      ) {
        console.warn(`[label] ⚠ ${p.assetId} 用户/人工标签为锁定态，跳过`)
        locked++
        continue
      }
      await db.query(UPSERT_SQL, [p.assetId, args.household, p.label.text])
      /*
       * real 模式：文本变了，旧向量必须失效并让 indexer 重算。
       * 先清向量再入队，顺序反了会出现「queued 但 embedding 还是旧的」窗口
       * （检索虽只认 ready，但人工排查时会被旧向量误导）。
       */
      if (indexMode === 'real') {
        await db.query(CLEAR_EMBEDDING_SQL, [p.assetId, args.household])
        await db.query(REQUEUE_ASSET_SQL, [p.assetId, args.household])
        requeued++
      }
      upserted++
    }
  } finally {
    await db.close()
  }

  console.log(
    `[label] 完成：upserted=${upserted} requeued=${requeued} skipped=${skipped} invalid=${invalid} locked=${locked} total=${entries.length}`
  )
  if (upserted + skipped + invalid + locked !== entries.length) {
    console.error('[label] 计数不闭合，请检查输入文件（有条目没有被归入任何一类）')
    process.exit(1)
  }
}

main().catch((err) => {
  console.error('[label] 失败：', err)
  process.exit(1)
})
