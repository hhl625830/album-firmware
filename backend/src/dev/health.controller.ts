import { Controller, Get } from '@nestjs/common'
import { lastAttestation } from '../common/ai-attest'
import { providerModes } from '../common/config'
import { Db } from '../common/db'

@Controller()
export class HealthController {
  constructor(private readonly db: Db) {}

  /**
   * 存活探针：顺手确认数据库真能查，避免「进程活着但连不上库」还报 200。
   *
   * `ai` 段是刻意加的：这台机器到底在跑真供应商还是桩，必须能一条 curl 问清。
   * 以前这个答案只存在于启动日志里，而启动日志在出事时早被刷掉了 —— 于是
   * 「以为是真供应商」能一路瞒到用户投诉。`attested` 是启动期自检的缓存快照，
   * 不在这里实时去探 ai-service（探活接口不该被下游拖慢）。
   */
  @Get('healthz')
  async health() {
    const row = await this.db.one<{ now: Date }>('SELECT now() AS now')
    const modes = providerModes()
    return {
      ok: true,
      db: process.env.DB_DRIVER || (process.env.DATABASE_URL ? 'postgres' : 'pglite'),
      storage: process.env.STORAGE_DRIVER || 'local',
      time: row ? new Date(row.now).toISOString() : null,
      ai: {
        asr: modes.asr,
        index: modes.index,
        declared_mock: modes.declared_mock,
        search_engine: String(process.env.SEARCH_ENGINE || 'mock-lexical').trim().toLowerCase(),
        attested: lastAttestation()
      }
    }
  }
}
