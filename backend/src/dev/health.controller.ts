import { Controller, Get } from '@nestjs/common'
import { Db } from '../common/db'

@Controller()
export class HealthController {
  constructor(private readonly db: Db) {}

  /** 存活探针：顺手确认数据库真能查，避免「进程活着但连不上库」还报 200 */
  @Get('healthz')
  async health() {
    const row = await this.db.one<{ now: Date }>('SELECT now() AS now')
    return {
      ok: true,
      db: process.env.DB_DRIVER || (process.env.DATABASE_URL ? 'postgres' : 'pglite'),
      storage: process.env.STORAGE_DRIVER || 'local',
      time: row ? new Date(row.now).toISOString() : null
    }
  }
}
