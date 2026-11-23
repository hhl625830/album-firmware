/**
 * maintenance.mjs — 回收任务与上传配额的直连验收（不起 HTTP）
 *
 * 为什么不塞进 e2e：这两件事的验证都需要改库里的时间戳（把 deleted_at 拨到 8 天前）
 * 或把配额压到极小，而 e2e 只能通过 API 操作，做不到「假装已经过了 7 天」。
 * 直接构造 service 更准，也更快。
 *
 * 覆盖：
 *   A 配额：已用 ≥ 上限 → 发票被拒，且错误码可读；去重命中不判配额
 *   B GC：只清超过保留期的、先对象后记录、uploads 外键先清、未到期的一条都不动
 */
import { createRequire } from 'node:module'
import { randomUUID } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'

const require = createRequire(import.meta.url)

const STORAGE_DIR = fs.mkdtempSync(path.join(os.tmpdir(), 'album-gc-'))
process.env.DB_DRIVER = 'pglite'
process.env.PGLITE_PATH = 'memory://'
process.env.STORAGE_DRIVER = 'local'
process.env.STORAGE_DIR = STORAGE_DIR
process.env.JWT_SECRET = 'gc-test'
process.env.STORAGE_SECRET = 'gc-test'
process.env.GC_RETENTION_DAYS = '7'
delete process.env.STORAGE_QUOTA_BYTES // 配额由库上的列控制，别被外部环境变量盖掉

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

/** 按真实路径铺三个对象，模拟「已经 PUT 上去了」 */
function putLayers(householdId, assetId) {
  const dir = path.join(STORAGE_DIR, 'h', householdId, assetId)
  fs.mkdirSync(dir, { recursive: true })
  const keys = []
  for (const [i, layer] of ['L0', 'L1', 'L2'].entries()) {
    const file = path.join(dir, `${layer}.jpg`)
    fs.writeFileSync(file, Buffer.alloc(100 + i, i))
    keys.push(file)
  }
  return keys
}

const { Db, migrate } = require('../dist/common/db.js')
const { StorageService } = require('../dist/common/storage.js')
const { UploadService } = require('../dist/upload/upload.service.js')
const { StorageGcService } = require('../dist/maintenance/storage-gc.service.js')

const db = await Db.open()
await migrate(db, () => {})

const storage = new StorageService()
const uploads = new UploadService(db, storage)
const gc = new StorageGcService(db, storage)

const sha = (s) => require('node:crypto').createHash('sha256').update(s).digest('hex')
const ticket = (n) => ({
  filename: `p${n}.jpg`,
  content_sha256: sha(`photo-${n}`),
  bytes: 300 * 1024,
  captured_at: null,
  layers: [
    { layer: 'L0', width: 1024, height: 768 },
    { layer: 'L1', width: 800, height: 480 },
    { layer: 'L2', width: 320, height: 192 }
  ]
})

/* ==================== A. 配额 ==================== */
console.log('\nA. 上传配额')
{
  const hh = randomUUID()
  await db.query(`INSERT INTO households (id, name) VALUES ($1, '配额户')`, [hh])

  // 已用 1MB，配额 1MB：等于上限即拒
  const used = randomUUID()
  await db.query(
    `INSERT INTO assets (id, household_id, content_sha256, bytes, upload_status)
     VALUES ($1, $2, $3, $4, 'verified')`,
    [used, hh, sha('already-there'), 1024 * 1024]
  )
  await db.query(`UPDATE households SET storage_quota_bytes = $2 WHERE id = $1`, [hh, 1024 * 1024])

  let code = null
  try {
    await uploads.createTickets(hh, ticket(1))
  } catch (e) {
    code = e.code
  }
  eq(code, 'STORAGE_QUOTA_EXCEEDED', 'A1 已用到达上限 → 拒绝发票')

  // 同一张（内容相同且已 verified）重传：去重先命中，不该被配额挡
  let deduped = null
  try {
    const r = await uploads.createTickets(hh, {
      ...ticket(1),
      content_sha256: sha('already-there')
    })
    deduped = r.deduped
  } catch (e) {
    deduped = 'threw:' + e.code
  }
  eq(deduped, true, 'A2 去重命中时不判配额（重传老照片不该被挡）')

  // 放宽配额后能正常发票
  await db.query(`UPDATE households SET storage_quota_bytes = 0 WHERE id = $1`, [hh])
  const okTicket = await uploads.createTickets(hh, ticket(2))
  ok(!!okTicket.upload_id && okTicket.puts.length === 3, 'A3 配额为 0（不限）时正常下发三层票')
  ok(
    okTicket.puts.every((p) => p.url.includes('/dev/storage') && p.headers['Content-Type'] === 'image/jpeg'),
    'A4 票面仍是预签名 PUT，Content-Type 已签进去'
  )
}

/* ==================== B. GC ==================== */
console.log('\nB. 回收任务')
{
  const hh = randomUUID()
  await db.query(`INSERT INTO households (id, name) VALUES ($1, '回收户')`, [hh])

  const mkAsset = async (daysAgo) => {
    const id = randomUUID()
    const files = putLayers(hh, id)
    await db.query(
      `INSERT INTO assets (id, household_id, content_sha256, bytes, upload_status, deleted_at)
       VALUES ($1, $2, $3, 300, 'verified', now() - ($4 || ' days')::interval)`,
      [id, hh, sha(`gc-${id}`), String(daysAgo)]
    )
    // uploads 有外键，先插一条，用来验证 GC 会先清它
    const up = randomUUID()
    await db.query(
      `INSERT INTO uploads (id, household_id, asset_id, content_sha256, layers, expires_at)
       VALUES ($1, $2, $3, $4, '[]'::jsonb, now())`,
      [up, hh, id, sha(`gc-${id}`)]
    )
    return { id, files, upId: up }
  }

  const old = await mkAsset(30)
  const recent = await mkAsset(2)
  const alive = await mkAsset(30)
  await db.query(`UPDATE assets SET deleted_at = NULL WHERE id = $1`, [alive.id])

  const r = await gc.purgeOnce()

  eq(r.scanned, 1, 'B1 一轮只扫到超过保留期的那一条')
  eq(r.rows, 1, 'B2 删掉 1 条记录')
  eq(
    old.files.map((f) => fs.existsSync(f)),
    [false, false, false],
    'B3 到期资产的三层文件都已从磁盘删除'
  )
  eq(
    recent.files.map((f) => fs.existsSync(f)),
    [false, false, false].map(() => true),
    'B4 未到期（2 天）的一条原样保留，给误删反悔留窗口'
  )
  eq(
    alive.files.map((f) => fs.existsSync(f)),
    [true, true, true],
    'B5 活着的照片一个字节都不动'
  )

  const gone = await db.one(`SELECT id FROM assets WHERE id = $1`, [old.id])
  eq(gone, null, 'B6 到期资产的记录已物理删除')
  const goneUpload = await db.one(`SELECT id FROM uploads WHERE id = $1`, [old.upId])
  eq(goneUpload, null, 'B7 外键指向它的 uploads 行先被清掉（否则外键报错）')
  const aliveRow = await db.one(`SELECT id FROM assets WHERE id = $1`, [alive.id])
  ok(!!aliveRow, 'B8 未删除的照片记录仍在')

  // 再跑一轮应该是空转：幂等
  const r2 = await gc.purgeOnce()
  eq([r2.scanned, r2.rows], [0, 0], 'B9 重复执行是空转（幂等）')
}

console.log('\n' + (fail === 0 ? 'ALL PASS' : 'FAILED') + `  pass=${pass} fail=${fail}`)
if (fail) console.log('失败项：', failures.join(' | '))
fs.rmSync(STORAGE_DIR, { recursive: true, force: true })
process.exit(fail === 0 ? 0 : 1)
