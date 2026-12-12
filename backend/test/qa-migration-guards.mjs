/**
 * qa-migration-guards.mjs — QA 独立验收（V1.7 Batch A · T23 迁移与库级护栏）
 *
 * **为什么单独写一个**：既有的 e2e 全部起服务（AUTO_MIGRATE），能证明"迁移能跑过去"，
 * 但证明不了这三件事，而它们正是架构 §1.5 / §7 点名的高危点：
 *   1. 迁移连跑两次 = 幂等（第二次 nothing to do）；
 *   2. **"一户两 owner" 存量脏数据**：归正必须发生在建唯一索引之前，
 *      否则迁移在半执行状态失败；且归正那段 UPDATE 重放时命中 0 行（不在事务里，只能靠 SQL 自证）；
 *   3. R5（一微信号多户）脏数据必须先给中文报错终止，而不是靠唯一约束抛看不懂的错。
 *
 * 做法：不 mock、不改业务代码，直连 pglite 跑真实的 `infra/migrations/*.sql`。
 *   - 阶段 A：先跑"整改前"的 16 个迁移 → 造 3 个 owner 的历史行 → 跑全量迁移；
 *   - 阶段 B：造"一个 user 在两户都活跃"的历史行 → 全量迁移必须报错终止。
 *
 * 运行：node test/qa-migration-guards.mjs（需先 npm run build）
 */
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { Db } from '../dist/common/db.js'
import { migrate } from '../dist/common/db.js'

const CWD = path.resolve(import.meta.dirname, '..')
const REAL_MIGRATIONS = path.resolve(CWD, '../infra/migrations')
const NEW_FILES = ['202612131200_member_ownership.sql', '202612131300_command_result_reason.sql']

let pass = 0
let fail = 0
const failures = []

function ok(cond, name, extra) {
  if (cond) {
    pass++
    console.log('  PASS ' + name)
  } else {
    fail++
    failures.push(name)
    console.log('  FAIL ' + name + (extra !== undefined ? '  → ' + JSON.stringify(extra) : ''))
  }
}
const eq = (a, b, name) => ok(JSON.stringify(a) === JSON.stringify(b), name, { got: a, want: b })

/** 整改前的迁移集合（去掉本次新增的两个文件），用来造"历史脏数据" */
function legacyDir() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'qa-legacy-migrations-'))
  for (const f of fs.readdirSync(REAL_MIGRATIONS)) {
    if (!f.endsWith('.sql') || NEW_FILES.includes(f)) continue
    fs.copyFileSync(path.join(REAL_MIGRATIONS, f), path.join(dir, f))
  }
  return dir
}

async function openDb(tag) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), `qa-mig-${tag}-`))
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = dir
  return Db.open()
}

async function runMigrations(db, dir) {
  process.env.MIGRATIONS_DIR = dir
  return migrate(db)
}

/* ============================== 阶段 A：幂等 + 一户多 owner 归正 ============================== */

async function stageA() {
  console.log('\nA. 连跑两次幂等 + 「一户三 owner」存量归正')
  const db = await openDb('a')

  const legacy = legacyDir()
  const first = await runMigrations(db, legacy)
  ok(first.length >= 16, `A.1 整改前迁移全部执行（${first.length} 个文件）`, first.length)

  // 历史行：三行 role 都是 owner（旧 DEFAULT 'owner' 的真实后果），created_at 递增
  const H = '11111111-1111-4111-8111-111111111111'
  const users = ['u1', 'u2', 'u3'].map((s, i) => `${i + 1}1111111-1111-4111-8111-111111111111`)
  await db.query('INSERT INTO households (id, name) VALUES ($1,$2)', [H, '脏数据户'])
  for (let i = 0; i < 3; i++) {
    await db.query('INSERT INTO users (id, openid) VALUES ($1,$2)', [users[i], 'openid-' + i])
    await db.query(
      `INSERT INTO members (id, household_id, user_id, role, created_at)
       VALUES ($1,$2,$3,'owner', now() - ($4 || ' minutes')::interval)`,
      [`${i + 1}2222222-2222-4222-8222-222222222222`, H, users[i], String(10 - i)]
    )
  }
  // 注意：此时还是"整改前"的 schema，没有 left_at 列，只能按 role 数
  const before = await db.query(
    `SELECT count(*)::int AS n FROM members WHERE household_id=$1 AND role='owner'`,
    [H]
  )
  eq(before[0].n, 3, 'A.2 夹具成立：归正前有 3 个 active owner')

  // 关键：此刻就把唯一索引建起来会直接失败 —— 迁移必须在建索引前先归正
  let applied = []
  let err = null
  try {
    applied = await runMigrations(db, REAL_MIGRATIONS)
  } catch (e) {
    err = e
  }
  ok(!err, 'A.3 全量迁移在「存量多 owner」下成功跑完（先归正、后建索引的顺序成立）', err?.message)
  ok(
    applied.includes('202612131200_member_ownership.sql'),
    'A.4 新迁移已记录为 applied',
    applied
  )

  const after = await db.query(
    `SELECT user_id FROM members WHERE household_id=$1 AND role='owner' AND left_at IS NULL`,
    [H]
  )
  eq(after.length, 1, 'A.5 归正后只剩 1 个 active owner')
  eq(after[0]?.user_id, users[0], 'A.6 活下来的是最早加入者（created_at 排序，不是随机）')

  const idx = await db.query(
    `SELECT indexname, indexdef FROM pg_indexes
      WHERE tablename='members' AND indexname IN ('members_one_owner_idx','members_one_active_household_idx')`
  )
  eq(idx.length, 2, 'A.7 两条唯一索引都存在')
  ok(
    idx.some((i) => /WHERE \(\(role = 'owner'::text\) AND \(left_at IS NULL\)\)/.test(i.indexdef)),
    'A.8 members_one_owner_idx 是 partial 唯一索引（role=owner 且 left_at IS NULL）',
    idx.map((i) => i.indexdef)
  )
  ok(
    idx.some((i) => /ON public\.members USING btree \(user_id\) WHERE \(left_at IS NULL\)/.test(i.indexdef)),
    'A.9 members_one_active_household_idx = UNIQUE(user_id) WHERE left_at IS NULL（R5 结构保证）',
    idx.map((i) => i.indexdef)
  )

  const roleDef = await db.query(
    `SELECT column_default FROM information_schema.columns
      WHERE table_name='members' AND column_name='role'`
  )
  eq(roleDef[0]?.column_default, null, 'A.10 members.role 已无 DEFAULT（忘写 role 不会变户主）')

  const invCols = await db.query(
    `SELECT column_name FROM information_schema.columns WHERE table_name='member_invites' ORDER BY ordinal_position`
  )
  const names = invCols.map((c) => c.column_name)
  for (const c of ['code', 'household_id', 'created_by_user_id', 'expires_at', 'used_at', 'created_at']) {
    ok(names.includes(c), `A.11 member_invites 列齐全：${c}`, names)
  }
  const invPk = await db.query(
    `SELECT a.attname FROM pg_index i
       JOIN pg_attribute a ON a.attrelid=i.indrelid AND a.attnum=ANY(i.indkey)
      WHERE i.indrelid='member_invites'::regclass AND i.indisprimary`
  )
  eq(invPk.map((r) => r.attname), ['code'], 'A.12 member_invites 主键就是 code')

  const assetsCol = await db.query(
    `SELECT column_name FROM information_schema.columns WHERE table_name='assets' AND column_name='uploaded_by_user_id'`
  )
  eq(assetsCol.length, 1, 'A.13 assets.uploaded_by_user_id 存在')

  const hhCols = await db.query(
    `SELECT column_name FROM information_schema.columns WHERE table_name='households' ORDER BY column_name`
  )
  const hhNames = hhCols.map((c) => c.column_name)
  ok(hhNames.includes('dissolved_at'), 'A.14 households.dissolved_at 存在', hhNames)
  // 红线核对（不是失败项，是留证）：Batch A 不该引入 place_index 行为
  console.log(
    `     [留证] households 现有列：${hhNames.join(', ')}` +
      (hhNames.some((c) => c.startsWith('place_index_'))
        ? '（含 place_index_* —— 来自 202612121000，业务代码零引用）'
        : '')
  )

  // 幂等：第二次整轮跑 → 0 个新文件
  const second = await runMigrations(db, REAL_MIGRATIONS)
  eq(second.length, 0, 'A.15 第二次 npm run migrate = nothing to do（applied 为空）')

  // 归正 UPDATE 的幂等：强制重放该文件，updated_at 不得被刷新（证明命中 0 行）
  const snap = async () =>
    (
      await db.query(
        `SELECT id, updated_at FROM members WHERE household_id=$1 ORDER BY created_at, id`,
        [H]
      )
    ).map((r) => `${r.id}|${new Date(r.updated_at).toISOString()}`)
  const beforeReplay = await snap()
  await db.query(`DELETE FROM schema_migrations WHERE version='202612131200_member_ownership.sql'`)
  const replayed = await runMigrations(db, REAL_MIGRATIONS)
  ok(replayed.includes('202612131200_member_ownership.sql'), 'A.16 强制重放该文件（验证幂等，不是靠 IF NOT EXISTS）')
  const afterReplay = await snap()
  eq(afterReplay, beforeReplay, 'A.17 重放后 members.updated_at 逐行未变（归正 UPDATE 命中 0 行）')
  const stillOne = await db.query(
    `SELECT count(*)::int AS n FROM members WHERE household_id=$1 AND role='owner' AND left_at IS NULL`,
    [H]
  )
  eq(stillOne[0].n, 1, 'A.18 重放后仍然恰有 1 个 owner')

  await db.onApplicationShutdown?.()
  return { pass, fail }
}

/* ==================== 阶段 B：R5 脏数据（一微信号多户）必须中文报错终止 ==================== */

async function stageB() {
  console.log('\nB. R5 脏数据：一个 user 在两户活跃 → 迁移必须终止并给中文原因')
  const db = await openDb('b')
  await runMigrations(db, legacyDir())

  const U = '33333333-3333-4333-8333-333333333333'
  const H1 = '44444444-4444-4444-8444-444444444444'
  const H2 = '55555555-5555-4555-8555-555555555555'
  await db.query('INSERT INTO users (id, openid) VALUES ($1,$2)', [U, 'openid-dup'])
  for (const [i, h] of [H1, H2].entries()) {
    await db.query('INSERT INTO households (id, name) VALUES ($1,$2)', [h, '户' + i])
    await db.query(
      `INSERT INTO members (id, household_id, user_id, role, created_at)
       VALUES ($1,$2,$3,'owner', now() - ($4 || ' minutes')::interval)`,
      [`${i + 1}6666666-6666-4666-8666-666666666666`, h, U, String(10 - i)]
    )
  }

  let err = null
  try {
    await runMigrations(db, REAL_MIGRATIONS)
  } catch (e) {
    err = e
  }
  ok(!!err, 'B.1 迁移在 R5 脏数据下明确失败（不会静默跳过）')
  ok(/R5/.test(String(err?.message)) || /一微信号多户/.test(String(err?.message)), 'B.2 报错是中文/带规则号，不是唯一约束的英文错', err?.message?.slice(0, 160))

  const idxB = await db.query(
    `SELECT indexname FROM pg_indexes WHERE tablename='members' AND indexname='members_one_owner_idx'`
  )
  eq(idxB.length, 0, 'B.3 失败发生在建索引之前（没有留下半建成的索引）')

  const rowsKept = await db.query(`SELECT count(*)::int AS n FROM members WHERE user_id=$1`, [U])
  eq(rowsKept[0].n, 2, 'B.4 不自动删人（两行都还在，交人工迁移单）')

  await db.onApplicationShutdown?.()
}

let exitCode = 1
try {
  await stageA()
  await stageB()
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('qa-migration-guards 崩溃：', err)
  exitCode = 1
} finally {
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
