/**
 * migrate.ts — 单独跑迁移（npm run migrate）
 * 容器启动时也可以 AUTO_MIGRATE=true 由 main.ts 自动执行；这里给 CI / 手工补库用。
 */
import 'reflect-metadata'
import { NestFactory } from '@nestjs/core'
import { Logger } from '@nestjs/common'
import * as dotenv from 'dotenv'
import path from 'node:path'
import { AppModule } from '../app.module'
import { Db, migrate } from '../common/db'

dotenv.config({ path: process.env.ENV_FILE || path.resolve(__dirname, '../../.env') })

async function main() {
  const logger = new Logger('migrate')
  /*
   * `logger: ['log']` 是硬要求，不是调试残留：
   * 迁移 CLI 的全部价值就是"能回答它到底做了什么"。只留 error/warn 时，
   * 成功的迁移（以及第二次的 `nothing to do`）在 stdout 上是**一片空白** ——
   * 既没法在 CI 里断言，也让人分不清"已是最新"和"根本没连上库"。
   */
  const app = await NestFactory.createApplicationContext(AppModule, { logger: ['error', 'warn', 'log'] })
  const db = app.get(Db)
  const applied = await migrate(db, (m) => logger.log(m))
  logger.log(applied.length ? `applied: ${applied.join(', ')}` : 'nothing to do')
  await app.close()
}

main().catch((err) => {
  console.error(err)
  process.exit(1)
})
