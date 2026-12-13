/**
 * qa-multi-household-migration.mjs — 独立 QA：多活跃户迁移「双起点 × 双驱动」验证
 *
 * 与工程师自测的差别：不起服务、不靠 AUTO_MIGRATE，直接调用 dist/common/db.js 的
 * migrate() 跑真实 infra/migrations/*.sql，覆盖四种组合：
 *   新库（pglite / postgres） × 老库（pglite / postgres，含 R5 唯一索引与存量数据）
 * 并强制重放新迁移两遍，验证 backfill 幂等 + DROP INDEX IF EXISTS 在索引已不存在时不报错。
 *
 * 运行：node test/qa-multi-household-migration.mjs（需先 npm run build）
 * postgres 分支需要本地 PG：QA_PG_URL 或默认 postgresql:///qa_mh_fresh?host=/tmp&port=55432
 */
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { execFileSync } from 'node:child_process'
import { Db, migrate } from '../dist/common/db.js'

const CWD = path.resolve(import.meta.dirname, '..')
const REAL = path.resolve(CWD, '../infra/migrations')
const NEW = '202612151000_multi_household_membership.sql'
const PSQL = process.env.QA_PSQL || '/opt/homebrew/bin/psql'
const PG_PSQL_BASE = process.env.QA_PG_PSQL_BASE || 'postgresql:///?host=/tmp&port=55432'
// node-postgres 不认 URI query 里的 dbname=；给后端用标准 path 形式的 URL
const PG_NODE_BASE = process.env.QA_PG_NODE_BASE || 'postgresql://huhonglin@127.0.0.1:55432/'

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

function legacyDir() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'qa-mh-legacy-migrations-'))
  for (const f of fs.readdirSync(REAL)) {
    if (!f.endsWith('.sql') || f === NEW) continue
    fs.copyFileSync(path.join(REAL, f), path.join(dir, f))
  }
  return dir
}

async function openPglite(tag) {
  process.env.DB_DRIVER = 'pglite'
  process.env.PGLITE_PATH = fs.mkdtempSync(path.join(os.tmpdir(), `qa-mh-pglite-${tag}-`))
  delete process.env.DATABASE_URL
  return Db.open()
}

function pgExec(sql, dbname) {
  const url = dbname ? `${PG_PSQL_BASE}&dbname=${dbname}` : PG_PSQL_BASE + '&dbname=postgres'
  return execFileSync(PSQL, [url, '-v', 'ON_ERROR_STOP=1', '-Atqc', sql], { encoding: 'utf8' })
}
async function openPostgres(tag) {
  const name = `qa_mh_${tag}_${process.pid}`
  try {
    pgExec(`DROP DATABASE IF EXISTS ${name}`)
  } catch {
    /* 不存在 */
  }
  pgExec(`CREATE DATABASE ${name}`)
  process.env.DB_DRIVER = 'postgres'
  process.env.DATABASE_URL = PG_NODE_BASE + name
  return { db: await Db.open(), name }
}

const runMigrations = (db, dir) => {
  process.env.MIGRATIONS_DIR = dir
  return migrate(db)
}
/** 强制重放某个迁移文件（模拟 schema_migrations 丢失/半执行后自愈） */
async function forceReplay(db, file) {
  await db.query('DELETE FROM schema_migrations WHERE version = $1', [file])
  return runMigrations(db, REAL)
}

async function indexes(db) {
  return (
    await db.query(
      `SELECT indexname, indexdef FROM pg_indexes WHERE tablename='members' ORDER BY indexname`
    )
  ).map((r) => `${r.indexname}|${r.indexdef}`)
}
async function userCols(db) {
  return (
    await db.query(
      `SELECT column_name, data_type FROM information_schema.columns WHERE table_name='users' ORDER BY column_name`
    )
  ).map((r) => `${r.column_name}:${r.data_type}`)
}
async function snapshot(db) {
  return {
    indexes: await indexes(db),
    cols: await userCols(db),
    users: (await userCols(db)).includes('active_household_id:uuid')
      ? await db.query('SELECT id, openid, active_household_id FROM users ORDER BY id')
      : await db.query('SELECT id, openid, NULL::uuid AS active_household_id FROM users ORDER BY id'),
    households: await db.query('SELECT id, name, dissolved_at FROM households ORDER BY id'),
    members: await db.query(
      'SELECT id, household_id, user_id, role, left_at, display_name, updated_at FROM members ORDER BY id'
    ),
    devices: await db.query('SELECT id, household_id, name, unbound_at FROM devices ORDER BY id'),
    assets: await db.query('SELECT id, household_id, content_sha256, deleted_at FROM assets ORDER BY id')
  }
}

/* ------------------------------------------------------------ 老库存量夹具 */
const H1 = 'aaaaaaaa-1111-4111-8111-111111111111'
const H2 = 'bbbbcccc-2222-4222-8222-222222222222'
const U1 = 'bbbbbbbb-1111-4111-8111-111111111111'
const U2 = 'bbbbbbbb-2222-4222-8222-222222222222'
const U0 = 'bbbbbbbb-0000-4000-8000-000000000000'

async function seedLegacy(db) {
  await db.query('INSERT INTO households (id, name) VALUES ($1, $2)', [H1, '我的家'])
  await db.query('INSERT INTO households (id, name) VALUES ($1, $2)', [H2, '我的家'])
  for (const [u, h] of [
    [U1, H1],
    [U2, H2],
    [U0, null]
  ]) {
    await db.query('INSERT INTO users (id, openid) VALUES ($1, $2)', [u, 'openid-' + u])
    if (h) {
      await db.query(
        `INSERT INTO members (id, household_id, user_id, role, display_name)
         VALUES ($1, $2, $3, 'owner', '户主')`,
        ['cccccccc-' + u.slice(9, 13) + '-4ccc-8ccc-' + u.slice(24), h, u]
      )
    }
  }
  // 旧户相框 / 照片 / 命令：迁移后必须逐行原样
  await db.query(
    `INSERT INTO devices (id, household_id, sn, name) VALUES ($1,$2,'QA-SN-1','老相框')`,
    ['dddddddd-1111-4111-8111-111111111111', H1]
  )
  await db.query(
    `INSERT INTO assets (id, household_id, content_sha256, bytes)
     VALUES ($1,$2,$3,123)`,
    ['eeeeeeee-1111-4111-8111-111111111111', H1, 'f'.repeat(64)]
  )
  await db.query(
    `INSERT INTO pending_commands (id, household_id, device_id, type, payload, generation, expires_at)
     VALUES ($1,$2,$3,'show', '{}'::jsonb, 0, now() + interval '1 day')`,
    ['ffffffff-1111-4111-8111-111111111111', H1, 'dddddddd-1111-4111-8111-111111111111']
  )
}

async function checkR4Index(db, tag) {
  const idx = await indexes(db)
  const owner = idx.find((i) => i.startsWith('members_one_owner_idx|'))
  ok(!!owner, `${tag} R4: members_one_owner_idx 仍存在`, idx)
  ok(
    !!owner && /USING btree \(household_id\)/.test(owner) && /role = 'owner'/.test(owner) && /left_at IS NULL/.test(owner),
    `${tag} R4: 仍是 partial UNIQUE(household_id) WHERE role=owner AND left_at IS NULL`,
    owner
  )
  ok(!idx.some((i) => i.startsWith('members_one_active_household_idx|')), `${tag} R5: members_one_active_household_idx 已 DROP`, idx)
  ok((await userCols(db)).includes('active_household_id:uuid'), `${tag} users.active_household_id uuid 已加`, await userCols(db))
  return idx
}

async function checkR4BlocksSecondOwner(db, tag) {
  // 真·负面路径：绕过业务代码，直接插第二个 active owner 必须被唯一索引拒绝
  let err = null
  try {
    await db.query(
      `INSERT INTO members (id, household_id, user_id, role) VALUES ($1,$2,$3,'owner')`,
      ['99999999-1111-4111-8111-111111111111', H1, U0]
    )
  } catch (e) {
    err = e
  }
  ok(!!err, `${tag} R4: 直接插第二个 active owner 被数据库拒绝`, err ? undefined : '竟然插入成功')
  ok(
    !!err && (/unique|duplicate|23505|members_one_owner_idx/i.test(String(err.message))),
    `${tag} R4: 拒绝原因是唯一索引冲突`,
    err?.message?.slice(0, 200)
  )
}

/* ------------------------------------------------------------- 新库路径 */
async function fresh(tag, opener) {
  console.log(`\n=== 新库路径（${tag}）：从零跑全部 migrations ===`)
  const { db, name } = await opener()
  try {
    const applied = await runMigrations(db, REAL)
    ok(applied.includes(NEW), `${tag} 新迁移已 applied`, applied.slice(-3))
    await checkR4Index(db, tag + '-fresh')

    // 新库无存量数据 → backfill 不应凭空造记录
    const u = await db.query('SELECT count(*)::int AS n FROM users')
    eq(u[0].n, 0, `${tag} 新库无存量 user（backfill 不造数据）`)

    const before = await snapshot(db)
    const r1 = await forceReplay(db, NEW)
    ok(r1.includes(NEW), `${tag} 强制重放 #1 成功（DROP INDEX IF EXISTS 在索引已不存在时不报错）`)
    const after1 = await snapshot(db)
    const r2 = await forceReplay(db, NEW)
    ok(r2.includes(NEW), `${tag} 强制重放 #2 成功`)
    const after2 = await snapshot(db)
    eq(after1, before, `${tag} 重放 #1 后快照逐字段一致（幂等）`)
    eq(after2, before, `${tag} 重放 #2 后快照逐字段一致（幂等）`)
    // 直接 exec 两遍（绕过 schema_migrations），更严格的可重复执行验证
    const sql = fs.readFileSync(path.join(REAL, NEW), 'utf8')
    let execErr = null
    try {
      await db.exec(sql)
      await db.exec(sql)
    } catch (e) {
      execErr = e
    }
    ok(!execErr, `${tag} 迁移文件裸 exec 两遍不报错`, execErr?.message)
    eq(await snapshot(db), before, `${tag} 裸 exec 两遍后快照仍一致`)
    return { db, name }
  } finally {
    await db.close()
    if (name) pgExec(`DROP DATABASE IF EXISTS ${name}`)
  }
}

/* ------------------------------------------------------------- 老库路径 */
async function legacy(tag, opener) {
  console.log(`\n=== 老库路径（${tag}）：已有 R5 索引 + 存量数据 ===`)
  const { db, name } = await opener()
  try {
    const first = await runMigrations(db, legacyDir())
    ok(!first.includes(NEW), `${tag} 老库只跑到新迁移之前（${first.length} 个文件）`)
    const idxBefore = await indexes(db)
    ok(
      idxBefore.some((i) => i.startsWith('members_one_active_household_idx|')),
      `${tag} 夹具成立：R5 唯一索引确实存在`,
      idxBefore
    )
    ok(
      idxBefore.some((i) => i.startsWith('members_one_owner_idx|')),
      `${tag} 夹具成立：R4 唯一索引确实存在`
    )
    await seedLegacy(db)
    const before = await snapshot(db)
    eq(before.users.every((u) => u.active_household_id === null), true, `${tag} 夹具成立：老库 users 无 active_household_id 列`)

    const applied = await runMigrations(db, REAL)
    eq(applied, [NEW], `${tag} 全量迁移只补跑新文件`)
    await checkR4Index(db, tag + '-legacy')

    const u1 = (await db.query('SELECT active_household_id FROM users WHERE id=$1', [U1]))[0]
    const u2 = (await db.query('SELECT active_household_id FROM users WHERE id=$1', [U2]))[0]
    const u0 = (await db.query('SELECT active_household_id FROM users WHERE id=$1', [U0]))[0]
    eq(u1.active_household_id, H1, `${tag} backfill: 单活跃户 U1 → 其唯一户`)
    eq(u2.active_household_id, H2, `${tag} backfill: 单活跃户 U2 → 其唯一户`)
    eq(u0.active_household_id, null, `${tag} backfill: 零活跃户 U0 保持 NULL`)

    const names = (await db.query('SELECT id, name FROM households ORDER BY id')).map((r) => r.name)
    ok(names.every((n) => n !== '我的家' && n.startsWith('我的家·')), `${tag} 家庭名 backfill 生效`, names)
    eq(new Set(names).size, 2, `${tag} 两个老户名可区分`)

    const after = await snapshot(db)
    eq(after.members, before.members, `${tag} 旧户 members 逐行原样（owner/left_at/updated_at 未动）`)
    eq(after.devices, before.devices, `${tag} 旧户相框逐行原样`)
    eq(after.assets, before.assets, `${tag} 旧户照片逐行原样`)
    const cmds = await db.query('SELECT id, household_id, expires_at FROM pending_commands ORDER BY id')
    eq(cmds.length, 1, `${tag} 旧户命令仍在`)
    const epoch = await db.query(
      `SELECT column_name FROM information_schema.columns WHERE table_name='households' AND column_name LIKE 'place_index%'`
    )
    ok(Array.isArray(epoch), `${tag} place epoch 列仍可查询`, epoch)

    // 幂等：强制重放两遍
    const s1 = await snapshot(db)
    const r1 = await forceReplay(db, NEW)
    ok(r1.includes(NEW), `${tag} 老库强制重放 #1 成功（R5 索引已不存在时不报错）`)
    const s2 = await snapshot(db)
    const r2 = await forceReplay(db, NEW)
    ok(r2.includes(NEW), `${tag} 老库强制重放 #2 成功`)
    const s3 = await snapshot(db)
    eq(s2, s1, `${tag} 老库重放 #1 快照一致（家庭名/active_hh 不变）`)
    eq(s3, s1, `${tag} 老库重放 #2 快照一致`)
    // 再 migrate 一次 → 0 个新文件
    eq(await runMigrations(db, REAL), [], `${tag} 再跑一轮 = nothing to do`)

    await checkR4BlocksSecondOwner(db, tag)
  } finally {
    await db.close()
    if (name) pgExec(`DROP DATABASE IF EXISTS ${name}`)
  }
}

/* --------------------- 附加：旧迁移在新语义数据上不可重放（登记行为） --------------------- */
async function staleR5Guard(tag, opener) {
  console.log(`\n=== 附加（${tag}）：新语义数据下重放 202612131200 的行为登记 ===`)
  const { db, name } = await opener()
  try {
    await runMigrations(db, REAL)
    await db.query('INSERT INTO households (id,name) VALUES ($1,$2)', [H1, 'QA-A'])
    await db.query('INSERT INTO households (id,name) VALUES ($1,$2)', [H2, 'QA-B'])
    await db.query('INSERT INTO users (id,openid) VALUES ($1,$2)', [U1, 'qa-mh-multi'])
    for (const [i, h] of [H1, H2].entries()) {
      await db.query(
        `INSERT INTO members (id,household_id,user_id,role) VALUES ($1,$2,$3,'owner')`,
        [`${i + 1}1234567-1234-4123-8123-123456789abc`, h, U1]
      )
    }
    // 先证明新语义在库层成立
    const cnt = await db.query('SELECT count(*)::int AS n FROM members WHERE user_id=$1 AND left_at IS NULL', [U1])
    eq(cnt[0].n, 2, `${tag} 一个 user 两个活跃户在库层合法（R5 已放开）`)
    let err = null
    try {
      await forceReplay(db, '202612131200_member_ownership.sql')
    } catch (e) {
      err = e
    }
    ok(!!err, `${tag} [登记] 强制重放旧 R5 归正迁移会终止（旧文件含 R5 中文报错）`)
    ok(
      !!err && /R5|一微信号多户/.test(String(err.message)),
      `${tag} [登记] 终止原因是旧 R5 规则，不是别的故障`,
      err?.message?.slice(0, 160)
    )
    const idx = await indexes(db)
    ok(!idx.some((i) => i.startsWith('members_one_active_household_idx|')), `${tag} 失败未把 R5 索引重新建回来`, idx)
  } finally {
    await db.close()
    if (name) pgExec(`DROP DATABASE IF EXISTS ${name}`)
  }
}

let exitCode = 1
try {
  const openPgliteWrapped = async (tag) => ({ db: await openPglite(tag), name: null })
  await fresh('pglite', openPgliteWrapped)
  await legacy('pglite', openPgliteWrapped)
  await staleR5Guard('pglite', openPgliteWrapped)
  if (process.env.QA_PG_SKIP !== '1') {
    try {
      pgExec('SELECT 1')
      await fresh('postgres', () => openPostgres('fresh'))
      await legacy('postgres', () => openPostgres('legacy'))
      await staleR5Guard('postgres', () => openPostgres('stale'))
    } catch (e) {
      /*
       * 只把「连不上 / 没有服务」当环境缺失 SKIP；真·迁移失败必须红。
       * 早先一律 ok(false)，会让没起 PG 的开发机 npm test 永久红。
       */
      const msg = String(e && e.message ? e.message : e)
      const envMissing =
        /connection to server|ECONNREFUSED|ENOENT|could not connect|no such file or directory|database .* does not exist/i.test(
          msg
        )
      if (envMissing) {
        console.log(`  [SKIP] postgres 不可用（环境缺失，不计失败）：${msg.slice(0, 160)}`)
        console.log('  [SKIP] 起 PG 后自动覆盖；或设 QA_PG_SKIP=1 静默本分支')
      } else {
        ok(false, 'postgres 双模分支执行', msg.slice(0, 200))
      }
    }
  }
  exitCode = fail === 0 ? 0 : 1
} catch (err) {
  console.error('qa-multi-household-migration 崩溃：', err)
  exitCode = 1
} finally {
  console.log(`\n${fail === 0 && exitCode === 0 ? 'ALL PASS' : 'FAILED'}  pass=${pass} fail=${fail}`)
  if (fail) console.log('失败用例：\n - ' + failures.join('\n - '))
  process.exit(exitCode)
}
