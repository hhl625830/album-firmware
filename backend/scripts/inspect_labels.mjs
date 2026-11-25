/**
 * inspect_labels.mjs — 只读检查 asset_index 里的标签来源，不碰生产库。
 *
 * 用法：node scripts/inspect_labels.mjs
 *
 * 安全策略：先把 PGlite 目录整个复制到临时目录，只打开副本查询。
 * 本项目曾因两个进程同开同一个 PGlite 目录写坏 WAL（丢过 20 条资产），
 * 所以这个脚本**没有**"直接打开生产目录"的参数，也不加载 .env。
 */
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { PGlite } from '@electric-sql/pglite'

const here = path.dirname(fileURLToPath(import.meta.url))
const root = path.resolve(here, '..')
const prod = path.resolve(process.env.PGLITE_PATH || path.join(root, 'var/pglite'))

if (!fs.existsSync(prod)) {
  console.error(`[inspect] 数据库目录不存在：${prod}`)
  process.exit(1)
}

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'pglite-inspect-'))
const copy = path.join(tmp, 'db')
console.log(`[inspect] 生产目录：${prod}`)
console.log(`[inspect] 只读副本：${copy}`)
fs.cpSync(prod, copy, { recursive: true })

let db = null
try {
  db = new PGlite(copy)
  const q = async (sql) => (await db.query(sql)).rows

  const tables = await q(
    `SELECT tablename FROM pg_tables WHERE schemaname='public' AND tablename IN ('assets','asset_index')`
  )
  if (tables.length !== 2) {
    throw new Error(`缺少表：${tables.map((t) => t.tablename).join(',')}`)
  }

  const totals = (await q(`
    SELECT
      (SELECT count(*) FROM assets)::int AS assets,
      (SELECT count(*) FROM asset_index)::int AS indexed,
      (SELECT count(*) FROM assets a
         LEFT JOIN asset_index ai ON ai.asset_id = a.id
        WHERE ai.asset_id IS NULL)::int AS without_index
  `))[0]

  console.log('\n=== 总量 ===')
  console.log(`asset 总数 ${totals.assets} · 有索引 ${totals.indexed} · 无索引 ${totals.without_index}`)

  const jobs = await q(`
    SELECT status, count(*)::int AS n FROM label_jobs GROUP BY status ORDER BY n DESC
  `).catch(() => null)
  if (jobs) {
    console.log('\n=== label_jobs 状态分布 ===')
    for (const r of jobs) console.log(`  ${String(r.status).padEnd(14)} ${String(r.n).padStart(3)} 条`)
    const orphan = (await q(`
      SELECT count(*)::int AS n FROM assets a
        LEFT JOIN asset_index ai ON ai.asset_id = a.id
        LEFT JOIN label_jobs j ON j.asset_id = a.id
       WHERE ai.asset_id IS NULL AND j.id IS NULL
    `))[0]
    console.log(`  无索引且无 job（worker 永远不会捞）：${orphan.n} 条`)
  }

  console.log('\n=== asset_index.source 分布 ===')
  const bySource = await q(`
    SELECT source, count(*)::int AS n,
           count(*) FILTER (WHERE search_text <> '')::int AS with_text
      FROM asset_index GROUP BY source ORDER BY n DESC
  `)
  for (const r of bySource) {
    const label =
      r.source === 'seed' ? '← 评测词表（人工预设，非照片内容）'
      : r.source === 'demo-vocab' ? '← 固定词表兜底（非照片内容）'
      : r.source === 'pipeline' ? '← 流水线真打标' : ''
    console.log(`  ${String(r.source).padEnd(14)} ${String(r.n).padStart(3)} 条（有文字 ${r.with_text}）${label}`)
  }

  const locked = await q(`
    SELECT label_source, count(*)::int AS n
      FROM asset_index GROUP BY label_source ORDER BY n DESC
  `).catch(() => null)
  if (locked) {
    console.log('\n=== label_source 分布 ===')
    for (const r of locked) console.log(`  ${String(r.label_source).padEnd(14)} ${String(r.n).padStart(3)} 条`)
  }

  console.log('\n=== 非 pipeline 的样本（可能是假标签）===')
  const seeded = await q(`
    SELECT ai.asset_id, ai.source, ai.household_id,
           left(ai.search_text, 60) AS preview, ai.updated_at
      FROM asset_index ai
     WHERE ai.source IS DISTINCT FROM 'pipeline'
     ORDER BY ai.updated_at DESC LIMIT 15
  `)
  if (!seeded.length) console.log('  （无）')
  for (const r of seeded) {
    console.log(`  ${r.asset_id}  [${r.source}]  ${r.preview || '(空)'}`)
  }

  console.log('\n=== pipeline 真打标样本（最近 5 条）===')
  const real = await q(`
    SELECT asset_id, left(search_text, 60) AS preview, updated_at
      FROM asset_index WHERE source = 'pipeline'
     ORDER BY updated_at DESC LIMIT 5
  `)
  if (!real.length) console.log('  （无）')
  for (const r of real) console.log(`  ${r.asset_id}  ${r.preview || '(空)'}  ${r.updated_at}`)
} catch (err) {
  console.error(`[inspect] 查询失败：${(err && err.message) || err}`)
  process.exitCode = 1
} finally {
  if (db) await db.close()
  fs.rmSync(tmp, { recursive: true, force: true })
  console.log('\n[inspect] 临时副本已删除，生产库未被打开。')
}
