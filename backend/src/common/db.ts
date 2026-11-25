/**
 * db.ts — 数据库访问
 *
 * 驱动二选一（同一套 SQL，不写方言分支）：
 *   postgres  Postgres 13+，走 pg 连接池（compose / 生产）
 *   pglite    内置 WASM Postgres，进程内跑（本机没有 Docker / PG 时用，也用于 e2e）
 *
 * 为什么不用 ORM：本期只有 9 张表、查询都是「按 household 取一段」，SQL 直写更清楚；
 * 而且迁移文件（infra/migrations/*.sql）本身就是唯一 schema 真相，ORM 再维护一份容易漂。
 */
import fs from 'node:fs'
import path from 'node:path'
import type { OnApplicationShutdown } from '@nestjs/common'

export type Row = Record<string, any>
export type QueryFn = <T = Row>(sql: string, params?: any[]) => Promise<T[]>

export type DbDriver = 'postgres' | 'pglite'

export class Db implements OnApplicationShutdown {
  private pool: any = null
  private lite: any = null
  /** pglite 目录锁的释放函数（memory:// 时为 null） */
  private releaseLock: (() => void) | null = null
  /** pglite 是单连接，事务必须串行，否则两个 tx 会互相踩 */
  private lock: Promise<unknown> = Promise.resolve()

  constructor(readonly driver: DbDriver) {}

  static async open(): Promise<Db> {
    const driver = (process.env.DB_DRIVER ||
      (process.env.DATABASE_URL ? 'postgres' : 'pglite')) as DbDriver

    const db = new Db(driver)
    if (driver === 'postgres') {
      const { Pool } = await import('pg')
      db.pool = new Pool({
        connectionString: process.env.DATABASE_URL,
        max: Number(process.env.PG_POOL_MAX || 8)
      })
      await db.pool.query('SELECT 1')
    } else {
      const { PGlite } = await import('@electric-sql/pglite')
      const dir = process.env.PGLITE_PATH || 'memory://'
      /*
       * 单实例锁。PGlite 是**进程内**的 WASM Postgres，它不提供跨进程互斥：
       * 两个 `node dist/main.js` 同时指向同一个目录时，双方都会「启动成功」，
       * 然后各自往同一份 pg_wal 里写 —— 结果就是 `PANIC: could not locate a valid
       * checkpoint record`，整个库起不来（本项目已经真踩过一次，靠 pg_resetwal 救回）。
       * 目录锁比「靠人记得别起两次」可靠：第二个进程在 open 阶段就拿到明确报错。
       */
      db.releaseLock = acquireDirLock(dir)
      db.lite = new PGlite(dir)
      await db.lite.waitReady
    }
    return db
  }

  async query<T = Row>(sql: string, params: any[] = []): Promise<T[]> {
    if (this.pool) {
      const res = await this.pool.query(sql, params)
      return res.rows as T[]
    }
    const res = await this.lite.query(sql, params)
    return (res.rows || []) as T[]
  }

  async one<T = Row>(sql: string, params: any[] = []): Promise<T | null> {
    const rows = await this.query<T>(sql, params)
    return rows.length ? rows[0] : null
  }

  /** 多语句 DDL（迁移用）；pglite 与 pg 都支持无参多语句 */
  async exec(sql: string): Promise<void> {
    if (this.pool) {
      await this.pool.query(sql)
      return
    }
    await this.lite.exec(sql)
  }

  /** 事务：pglite 下串行化，pg 下取独立连接 */
  async tx<T>(fn: (q: QueryFn) => Promise<T>): Promise<T> {
    if (this.pool) {
      const client = await this.pool.connect()
      const q: QueryFn = async (sql, params = []) => (await client.query(sql, params)).rows
      try {
        await client.query('BEGIN')
        const out = await fn(q)
        await client.query('COMMIT')
        return out
      } catch (err) {
        await client.query('ROLLBACK').catch(() => {})
        throw err
      } finally {
        client.release()
      }
    }

    const run = this.lock.then(async () => {
      await this.lite.exec('BEGIN')
      try {
        const out = await fn(async (sql, params = []) => (await this.lite.query(sql, params)).rows)
        await this.lite.exec('COMMIT')
        return out
      } catch (err) {
        await this.lite.exec('ROLLBACK').catch(() => {})
        throw err
      }
    })
    // 无论成败都放开队列，避免一次失败把后续事务全堵死
    this.lock = run.catch(() => {})
    return run as Promise<T>
  }

  /**
   * 新表（album_prefs）RLS 的唯一 household_id 注入点。
   *
   * 在事务里用 set_config(..., true) 等价于 `SET LOCAL app.household_id = $1`：
   * pg / pglite 都支持参数化调用，且事务结束后自动失效，不会把租户上下文泄漏给
   * 同一连接池的下一个请求。既有 query()/tx() 的行为完全不变 —— 只有显式调用
   * 本方法的事务才带租户上下文。
   *
   * 调用方传入的 householdId 必须来自鉴权会话（ctxOf(req).householdId），
   * 绝不能取请求体 / query / path。
   */
  async withHousehold<T>(householdId: string, fn: (q: QueryFn) => Promise<T>): Promise<T> {
    if (!/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(householdId || '')) {
      throw new Error('withHousehold: household_id 必须是 uuid（只能由鉴权会话派生）')
    }
    return this.tx(async (q) => {
      await q("SELECT set_config('app.household_id', $1, true)", [householdId])
      return fn(q)
    })
  }

  /**
   * 关库。**必须幂等**：AppModule 关闭与测试里的 app.close() 可能同时走到这里，
   * 第二次 close 一个已关的 pglite 会抛，反而把优雅退出变成非零退出。
   */
  async close(): Promise<void> {
    const pool = this.pool
    const lite = this.lite
    const release = this.releaseLock
    this.pool = null
    this.lite = null
    this.releaseLock = null
    if (pool) await pool.end()
    if (lite) await lite.close()
    /* 锁必须在库真正关掉之后再释放，否则下一个进程可能在 WAL 还没落盘时就进来 */
    if (release) release()
  }

  /**
   * 优雅关闭钩子（Nest `app.enableShutdownHooks()` 会在 SIGTERM/SIGINT 时调用）。
   *
   * 没有这一步时，进程被 SIGTERM 打断的瞬间 WASM Postgres 正在写 WAL：
   * 数据目录会留下「checkpoint 记录不完整」的尾巴，下次启动直接
   * `PANIC: could not locate a valid checkpoint record` → 整个后端起不来
   * （2026-11-25 就撞过一次，最后靠 pg_resetwal 才把数据救回来）。
   * 所以这不是「退出得干不干净」的问题，而是「还能不能再次启动」的问题。
   */
  async onApplicationShutdown(): Promise<void> {
    await this.close()
  }
}


/** 进程是否还活着：EPERM 表示存在但不属于我们，也算活着 */
function pidAlive(pid: number): boolean {
  try {
    process.kill(pid, 0)
    return true
  } catch (e: any) {
    return e?.code === 'EPERM'
  }
}

/**
 * 目录级单实例锁。返回释放函数；`memory://` 不落盘，不需要锁。
 *
 * 锁文件放在**数据目录的同级**（`var/.pglite.lock`）而不是目录内部：
 * PGlite 首次启动要在空目录里跑 initdb，而 initdb 拒绝在非空目录初始化 ——
 * 锁文件一旦落在里面，全新部署会直接 `Program terminated with exit(1)`，
 * 且报错完全看不出原因（本项目真踩过）。同级文件既不污染备份，也不挡 initdb。
 *
 * 记录的是 pid 而不是时间戳：容器重启后 pid 会被复用，但那种情况下 `pidAlive(pid)`
 * 恰好为 false（旧进程已死），锁会被接管 —— 唯一会误判的是 pid 恰好被无关进程占用，
 * 代价是「需要手动删一个文件」，远小于「两份进程写坏 WAL」。
 */
function acquireDirLock(dir: string): (() => void) | null {
  if (!dir || dir === 'memory://' || dir.startsWith('memory:')) return null
  const abs = path.resolve(dir)
  fs.mkdirSync(path.dirname(abs), { recursive: true })
  const lockPath = path.join(path.dirname(abs), `.${path.basename(abs)}.lock`)

  if (fs.existsSync(lockPath)) {
    const holder = Number(String(fs.readFileSync(lockPath, 'utf8')).trim())
    if (Number.isInteger(holder) && holder > 0 && holder !== process.pid && pidAlive(holder)) {
      throw new Error(
        `数据库目录 ${dir} 正被进程 ${holder} 占用（${lockPath}）。\n` +
          `PGlite 不支持多进程并发打开同一目录：两个实例会同时写 pg_wal，直接写坏库。\n` +
          `先停掉旧进程（kill -TERM ${holder}）；确认它已退出后若仍报错，删除 ${lockPath} 再启动。`
      )
    }
  }

  fs.writeFileSync(lockPath, String(process.pid), { mode: 0o600 })
  return () => {
    try {
      /* 只删自己的锁：避免把接管者的锁删掉 */
      if (String(fs.readFileSync(lockPath, 'utf8')).trim() === String(process.pid)) fs.unlinkSync(lockPath)
    } catch {
      /* 文件已不在，目的已达成 */
    }
  }
}

/** 迁移目录：容器里可用 MIGRATIONS_DIR 覆盖 */
export function migrationsDir(): string {  return process.env.MIGRATIONS_DIR || path.resolve(__dirname, '../../../infra/migrations')
}

/**
 * 只前滚迁移（开发文档 §3.5）。每个文件整体执行，文件名即版本号；
 * 已执行过的记录在 schema_migrations，重复启动不会重放。
 */
export async function migrate(db: Db, log: (msg: string) => void = () => {}): Promise<string[]> {
  await db.exec(`CREATE TABLE IF NOT EXISTS schema_migrations (
    version text PRIMARY KEY,
    applied_at timestamptz NOT NULL DEFAULT now()
  )`)

  const dir = migrationsDir()
  if (!fs.existsSync(dir)) {
    log(`迁移目录不存在，跳过：${dir}`)
    return []
  }

  const files = fs
    .readdirSync(dir)
    .filter((f) => f.endsWith('.sql'))
    .sort()

  const done = new Set((await db.query<{ version: string }>('SELECT version FROM schema_migrations')).map((r) => r.version))
  const applied: string[] = []

  for (const file of files) {
    if (done.has(file)) continue
    const sql = fs.readFileSync(path.join(dir, file), 'utf8')
    /*
     * 文件整体走 exec（多语句），不放进事务：pglite 的 query() 只吃单语句，
     * 用 exec 才能让两种驱动跑同一份 SQL。代价是「执行成功但记版本失败」可能半途而废，
     * 因此迁移文件里的 DDL 一律 IF NOT EXISTS，重放安全。
     */
    await db.exec(sql)
    await db.query('INSERT INTO schema_migrations (version) VALUES ($1) ON CONFLICT DO NOTHING', [file])
    applied.push(file)
    log(`applied ${file}`)
  }
  return applied
}

/**
 * 函数式入口：与 `db.withHousehold(hh, fn)` 完全等价，给不方便持有 Db 实例的调用方用。
 * 只有一层转发，租户注入逻辑仍只有 Db.withHousehold 一处。
 */
export function withHousehold<T>(db: Db, householdId: string, fn: (q: QueryFn) => Promise<T>): Promise<T> {
  return db.withHousehold<T>(householdId, fn)
}
