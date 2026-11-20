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

export type Row = Record<string, any>
export type QueryFn = <T = Row>(sql: string, params?: any[]) => Promise<T[]>

export type DbDriver = 'postgres' | 'pglite'

export class Db {
  private pool: any = null
  private lite: any = null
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
      db.lite = new PGlite(process.env.PGLITE_PATH || 'memory://')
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

  async close(): Promise<void> {
    if (this.pool) await this.pool.end()
    if (this.lite) await this.lite.close()
  }
}

/** 迁移目录：容器里可用 MIGRATIONS_DIR 覆盖 */
export function migrationsDir(): string {
  return process.env.MIGRATIONS_DIR || path.resolve(__dirname, '../../../infra/migrations')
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
