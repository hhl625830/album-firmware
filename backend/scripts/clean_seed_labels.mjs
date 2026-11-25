/**
 * clean_seed_labels.mjs — 清除所有非 pipeline 的假标签，并为需要打标的资产重新入队。
 *
 * 用法：
 *   node scripts/clean_seed_labels.mjs           # dry-run（默认），只打印将做的事
 *   node scripts/clean_seed_labels.mjs --apply   # 备份 + 真正写库
 *
 * 安全策略：
 *   1. 检测到后端仍在运行（8000 端口 / .pglite.lock）直接拒绝；
 *      本项目曾因两个进程同开一个 PGlite 目录写坏 WAL，丢过 20 条资产。
 *   2. --apply 时先把整个 var/pglite 复制到同级备份目录，再打开生产库。
 *   3. 删除与入队/重置在同一个 PGlite 事务内完成，失败整体回滚。
 *   4. 只删 source <> 'pipeline' 的索引行（seed / demo-vocab），真 VLM 结果保留。
 */
import fs from 'node:fs'
import net from 'node:net'
import path from 'node:path'
import { randomUUID } from 'node:crypto'
import { fileURLToPath } from 'node:url'
import { PGlite } from '@electric-sql/pglite'

const here = path.dirname(fileURLToPath(import.meta.url))
const root = path.resolve(here, '..')
const prod = path.resolve(process.env.PGLITE_PATH || path.join(root, 'var/pglite'))
const lock = path.resolve(prod, '..', '.pglite.lock')
const apply = process.argv.includes('--apply')

function portOpen(port) {
  return new Promise((resolve) => {
    const s = net.createConnection({ host: '127.0.0.1', port })
    s.once('connect', () => { s.destroy(); resolve(true) })
    s.once('error', () => resolve(false))
    s.setTimeout(700, () => { s.destroy(); resolve(false) })
  })
}

if (!fs.existsSync(prod)) {
  console.error(`[clean] 数据库目录不存在：${prod}`)
  process.exit(1)
}
if (fs.existsSync(lock)) {
  console.error(`[clean] 检测到锁文件 ${lock}，后端可能仍在运行。请先停止后端再执行。`)
  process.exit(1)
}
if (await portOpen(8000)) {
  console.error('[clean] 127.0.0.1:8000 仍有服务监听，请先停止后端。')
  process.exit(1)
}

let backup = null
if (apply) {
  backup = `${prod}.backup-pre-label-clean-${new Date().toISOString().replace(/[-:T]/g, '').slice(0, 14)}`
  if (fs.existsSync(backup)) {
    console.error(`[clean] 备份目录已存在，拒绝覆盖：${backup}`)
    process.exit(1)
  }
  console.log(`[clean] 备份中：${prod} → ${backup}`)
  fs.cpSync(prod, backup, { recursive: true })
  console.log(`[clean] 备份完成（${(fs.statSync(backup).isDirectory() ? '目录' : '文件')}）`)
} else {
  console.log('[clean] DRY-RUN：只打印计划，不写库。要执行请加 --apply')
}

let db = null
try {
  db = new PGlite(prod)
  await db.waitReady
  const q = async (sql, params = []) => (await db.query(sql, params)).rows

  const fake = await q(`
    SELECT ai.asset_id, ai.source, ai.label_source, left(ai.search_text, 24) AS preview
      FROM asset_index ai WHERE ai.source IS DISTINCT FROM 'pipeline'
     ORDER BY ai.updated_at DESC
  `)
  console.log(`\n=== 待清除的假索引：${fake.length} 条 ===`)
  for (const r of fake) console.log(`  ${r.asset_id} [${r.source}/${r.label_source}] ${r.preview || '(空)'}`)

  const need = await q(`
    SELECT a.id AS asset_id, a.household_id,
           a.layers->'L0'->>'key' AS l0_key,
           (a.layers->'L0'->>'width')::int AS l0_w,
           (a.layers->'L0'->>'height')::int AS l0_h,
           j.id AS job_id, j.status AS job_status
      FROM assets a
      LEFT JOIN asset_index ai ON ai.asset_id = a.id
      LEFT JOIN label_jobs j ON j.asset_id = a.id
     WHERE a.deleted_at IS NULL
       AND (ai.asset_id IS NULL OR ai.source IS DISTINCT FROM 'pipeline')
     ORDER BY a.created_at
  `)
  const tooBig = need.filter((r) => Math.max(Number(r.l0_w || 0), Number(r.l0_h || 0)) > 1024)
  console.log(`\n=== 需要（重新）入队打标：${need.length} 条 ===`)
  console.log(`  其中已有 job：${need.filter((r) => r.job_id).length} 条，无 job：${need.filter((r) => !r.job_id).length} 条`)
  if (tooBig.length) {
    console.log(`  ⚠️ L0 长边 >1024 会被 worker 判 L0_TOO_LARGE：${tooBig.length} 条`)
    for (const r of tooBig) console.log(`     ${r.asset_id} ${r.l0_w}x${r.l0_h}`)
  }

  if (!apply) {
    console.log('\n[clean] DRY-RUN 结束，未写入任何数据。')
  } else {
    await db.transaction(async (tx) => {
      const del = await tx.query(`DELETE FROM asset_index WHERE source IS DISTINCT FROM 'pipeline'`)
      console.log(`\n[clean] 已删除假索引 ${del.affectedRows ?? fake.length} 行`)

      let inserted = 0
      let reset = 0
      for (const r of need) {
        const res = await tx.query(
          `INSERT INTO label_jobs (id, asset_id, household_id, status, attempts, next_run_at, created_at, updated_at)
           VALUES ($1, $2, $3, 'queued', 0, now(), now(), now())
           ON CONFLICT (asset_id) DO UPDATE SET
             status = 'queued', attempts = 0, next_run_at = now(),
             last_error_code = NULL, skipped_reason = NULL, updated_at = now()
           WHERE label_jobs.status <> 'queued' OR label_jobs.attempts <> 0`,
          [randomUUID(), r.asset_id, r.household_id]
        )
        if ((res.affectedRows ?? 0) > 0) {
          if (r.job_id) reset++
          else inserted++
        }
      }
      console.log(`[clean] 新建 job ${inserted} 条，重置 job ${reset} 条`)
    })
    console.log(`[clean] 事务已提交。备份保留在 ${backup}`)
  }
} catch (err) {
  console.error(`[clean] 失败：${(err && err.message) || err}`)
  process.exitCode = 1
} finally {
  if (db) await db.close()
}
