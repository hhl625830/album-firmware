/**
 * qa-migration-guards.mjs — QA 独立验收（V1.7 Batch A · T23 迁移与库级护栏）
 *
 * **为什么单独写一个**：既有的 e2e 全部起服务（AUTO_MIGRATE），能证明"迁移能跑过去"，
 * 但证明不了这三件事，而它们正是架构 §1.5 / §7 点名的高危点：
 *   1. 迁移连跑两次 = 幂等（第二次 nothing to do）；
 *   2. **"一户两 owner" 存量脏数据**：归正必须发生在建唯一索引之前，
 *      否则迁移在半执行状态失败；且归正那段 UPDATE 重放时命中 0 行（不在事务里，只能靠 SQL 自证）；
 *   3. 唯一索引集合在**新语义**下正确：R4（一户恰一 owner）保留，R5（一微信号多户）由
 *      产品决策放开 → 202612151000 把它 DROP 掉，且该动作可重复执行。
 *
 * 做法：不 mock、不改业务代码，直连 pglite 跑真实的 `infra/migrations/*.sql`。
 *   - 阶段 A：先跑"整改前"的迁移 → 造 3 个 owner 的历史行 → 跑全量迁移 → 强制重放验证幂等；
 *   - 阶段 B：R5 的前后对照 —— 老库（有 R5 索引）拒绝第二个活跃户；跑完新迁移后允许；
 *     并登记"重放旧 R5 归正迁移会重新建回索引/报错"这一前滚脆弱点。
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
const OWNERSHIP_FILE = '202612131200_member_ownership.sql'
const MULTI_HH_FILE = '202612151000_multi_household_membership.sql'
/** 整改前的迁移集合：把本次相关的三个文件都摘掉（含多活跃户新迁移，否则它引用 left_at 会失败） */
const NEW_FILES = [OWNERSHIP_FILE, '202612131300_command_result_reason.sql', MULTI_HH_FILE]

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

/** 只摘掉「多活跃户」新迁移的集合：用于造"老库仍有 R5 索引"的起点 */
function preMultiDir() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'qa-pre-multi-'))
  for (const f of fs.readdirSync(REAL_MIGRATIONS)) {
    if (!f.endsWith('.sql') || f === MULTI_HH_FILE) continue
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
  eq(idx.length, 1, 'A.7 唯一索引只剩 R4 一条（R5 已由产品决策放开）', idx.map((i) => i.indexname))
  ok(
    idx.some((i) => /WHERE \(\(role = 'owner'::text\) AND \(left_at IS NULL\)\)/.test(i.indexdef)),
    'A.8 members_one_owner_idx 是 partial 唯一索引（role=owner 且 left_at IS NULL）',
    idx.map((i) => i.indexdef)
  )
  ok(
    !idx.some((i) => i.indexname === 'members_one_active_household_idx'),
    'A.9 members_one_active_household_idx 已被 202612151000 DROP（R5 放开）',
    idx.map((i) => i.indexdef)
  )
  ok(
    idx.some((i) => /ON public\.members USING btree \(household_id\) WHERE \(\(role = 'owner'::text\) AND \(left_at IS NULL\)\)/.test(i.indexdef)),
    'A.9b R4 仍是 partial UNIQUE(household_id) WHERE role=owner AND left_at IS NULL',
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
  await db.query(`DELETE FROM schema_migrations WHERE version=$1`, [OWNERSHIP_FILE])
  const replayed = await runMigrations(db, REAL_MIGRATIONS)
  ok(replayed.includes(OWNERSHIP_FILE), 'A.16 强制重放该文件（验证幂等，不是靠 IF NOT EXISTS）')
  const afterReplay = await snap()
  eq(afterReplay, beforeReplay, 'A.17 重放后 members.updated_at 逐行未变（归正 UPDATE 命中 0 行）')
  const stillOne = await db.query(
    `SELECT count(*)::int AS n FROM members WHERE household_id=$1 AND role='owner' AND left_at IS NULL`,
    [H]
  )
  eq(stillOne[0].n, 1, 'A.18 重放后仍然恰有 1 个 owner')

  /*
   * 前滚脆弱点（登记，不是本次新增的缺陷）：旧迁移 202612131200 里仍写着
   * `CREATE UNIQUE INDEX IF NOT EXISTS members_one_active_household_idx`。
   * 一旦它在多活跃户新语义下被重放（schema_migrations 丢失、手工补库），
   * R5 索引会被重新建回 —— 也就是说"重放旧迁移"会撤销产品决策。
   * 正确姿势永远是重放完后继续跑到最新（这里 A.20 就是这件事）。
   */
  const idxAfterReplay = await db.query(
    `SELECT indexname FROM pg_indexes WHERE tablename='members' AND indexname='members_one_active_household_idx'`
  )
  eq(idxAfterReplay.length, 1, 'A.19 [登记] 重放旧 R5 迁移会把 members_one_active_household_idx 建回（旧文件与新语义不兼容）')
  const beforeRerun = await snap()
  await db.query(`DELETE FROM schema_migrations WHERE version=$1`, [MULTI_HH_FILE])
  const rerun = await runMigrations(db, REAL_MIGRATIONS)
  ok(rerun.includes(MULTI_HH_FILE), 'A.20 再重放最新迁移（前滚到最新即可恢复 R5 放开）')
  const idxFinal = await db.query(
    `SELECT indexname FROM pg_indexes WHERE tablename='members' AND indexname='members_one_active_household_idx'`
  )
  eq(idxFinal.length, 0, 'A.21 最新迁移重跑后 R5 索引再次不存在')
  eq(await snap(), beforeRerun, 'A.22 这一轮往返后 members 行逐字段未变（数据未被迁移反复改写）')

  await db.onApplicationShutdown?.()
  return { pass, fail }
}

/* ============ 阶段 B：R5 放开的前后对照（老库拒绝 → 新语义允许 → 旧迁移重放登记） ============ */

async function stageB() {
  console.log('\nB. R5 前后对照：老库拒绝第二个活跃户 → 新迁移后允许')
  const db = await openDb('b')
  await runMigrations(db, preMultiDir())

  const U = '33333333-3333-4333-8333-333333333333'
  const H1 = '44444444-4444-4444-8444-444444444444'
  const H2 = '55555555-5555-4555-8555-555555555555'
  await db.query('INSERT INTO users (id, openid) VALUES ($1,$2)', [U, 'openid-dup'])
  for (const [i, h] of [H1, H2].entries()) {
    await db.query('INSERT INTO households (id, name) VALUES ($1,$2)', [h, '户' + i])
  }
  await db.query(
    `INSERT INTO members (id, household_id, user_id, role, created_at)
     VALUES ($1,$2,$3,'owner', now())`,
    ['16666666-6666-4666-8666-666666666666', H1, U]
  )

  // B.1 老库（R5 索引还在）插入第二个活跃户必须被索引拒绝 —— 这是老语义的结构证明
  let oldErr = null
  try {
    await db.query(
      `INSERT INTO members (id, household_id, user_id, role, created_at)
       VALUES ($1,$2,$3,'owner', now())`,
      ['26666666-6666-4666-8666-666666666666', H2, U]
    )
  } catch (e) {
    oldErr = e
  }
  ok(!!oldErr, 'B.1 老库（R5 索引存在）第二个活跃户被数据库拒绝')
  ok(
    !!oldErr && /unique|duplicate|23505|members_one_active_household_idx/i.test(String(oldErr.message)),
    'B.2 拒绝原因就是 R5 唯一索引（不是别的约束）',
    oldErr?.message?.slice(0, 160)
  )

  // B.3 跑完新迁移后，同一个 user 两个活跃户成立
  const applied = await runMigrations(db, REAL_MIGRATIONS)
  ok(applied.includes(MULTI_HH_FILE), 'B.3 多活跃户迁移已 applied', applied)
  let newErr = null
  try {
    await db.query(
      `INSERT INTO members (id, household_id, user_id, role, created_at)
       VALUES ($1,$2,$3,'owner', now())`,
      ['26666666-6666-4666-8666-666666666666', H2, U]
    )
  } catch (e) {
    newErr = e
  }
  ok(!newErr, 'B.4 新语义下同一个 user 可在两户同时活跃（R5 已放开）', newErr?.message)
  const rowsKept = await db.query(`SELECT count(*)::int AS n FROM members WHERE user_id=$1 AND left_at IS NULL`, [U])
  eq(rowsKept[0].n, 2, 'B.5 两行都保留（不自动删人）')

  // B.6 登记：新语义数据下重放旧 R5 归正迁移会以中文报错终止
  let replayErr = null
  try {
    await forceReplay(db, OWNERSHIP_FILE)
  } catch (e) {
    replayErr = e
  }
  ok(!!replayErr, 'B.6 [登记] 多活跃户数据下重放旧 R5 归正迁移会终止（前滚脆弱点）')
  ok(
    !!replayErr && (/R5/.test(String(replayErr.message)) || /一微信号多户/.test(String(replayErr.message))),
    'B.7 [登记] 终止原因是旧 R5 规则，报错可读（不是唯一约束的英文错）',
    replayErr?.message?.slice(0, 160)
  )
  const idxB = await db.query(
    `SELECT indexname FROM pg_indexes WHERE tablename='members' AND indexname='members_one_active_household_idx'`
  )
  eq(idxB.length, 0, 'B.8 失败发生在建索引之前（没有把 R5 索引半建回来）')

  await db.onApplicationShutdown?.()
}

async function forceReplay(db, file) {
  await db.query('DELETE FROM schema_migrations WHERE version=$1', [file])
  process.env.MIGRATIONS_DIR = REAL_MIGRATIONS
  return migrate(db)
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
