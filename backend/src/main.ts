/**
 * main.ts — 启动
 *
 * 顺序：读 .env → 连库 → 迁移（开发默认自动）→ 起 HTTP。
 * 迁移放在 listen 之前：接口一旦可访问，表就必须齐，不能出现「服务起来了但表还没建」的窗口。
 */
import 'reflect-metadata'
import { NestFactory } from '@nestjs/core'
import { Logger } from '@nestjs/common'
import express from 'express'
import * as dotenv from 'dotenv'
import path from 'node:path'
import { AppModule } from './app.module'
import { Db, migrate } from './common/db'
import { ApiExceptionFilter, traceMiddleware } from './common/http'

dotenv.config({ path: process.env.ENV_FILE || path.resolve(__dirname, '../.env') })

async function bootstrap() {
  const logger = new Logger('bootstrap')
  const port = Number(process.env.PORT || 8000)

  const app = await NestFactory.create(AppModule, { bodyParser: true, logger: ['error', 'warn', 'log'] })
  app.enableShutdownHooks()

  // 预签名 PUT 是裸二进制：这条路径必须用 raw body，不能被 JSON 解析器吃掉
  app.use('/dev/storage', express.raw({ type: '*/*', limit: '48mb' }))
  /*
   * 语音上行同理：`POST /v1/devices/voice/query` 的 body 是一段 WAV，不是 JSON。
   *
   * limit 给 512kb 而业务上限是 327680B（voice-audio.ts）：body-parser 超限抛的是
   * 自己的 413，会把「音频太大」这条业务错误（AUDIO_TOO_LARGE + 我方 bug 的语义）
   * 吞成一条框架错误。两档留 1.5 倍差，业务判定永远先命中。
   *
   * 按 path 挂载，不影响任何 JSON 路由：express.raw 只在 Content-Type 命中时解析，
   * 其它请求原样交给下游（JSON 解析器早已把它们吃掉了）。
   */
  app.use(
    '/v1/devices/voice',
    express.raw({ type: ['audio/wav', 'audio/x-wav', 'audio/wave', 'application/octet-stream'], limit: '512kb' })
  )
  app.use(traceMiddleware)
  app.useGlobalFilters(new ApiExceptionFilter())

  const db = app.get(Db)
  if (String(process.env.AUTO_MIGRATE || 'true') === 'true') {
    const applied = await migrate(db, (m) => logger.log(m))
    logger.log(applied.length ? `迁移完成：${applied.join(', ')}` : '迁移已是最新')
  }

  await app.listen(port, process.env.HOST || '0.0.0.0')
  logger.log(`listening on ${port} · db=${process.env.DB_DRIVER || 'auto'} · storage=${process.env.STORAGE_DRIVER || 'local'}`)
}

bootstrap().catch((err) => {
  // 启动失败必须非零退出，否则容器编排会以为进程健康
  console.error('[bootstrap] 启动失败', err)
  process.exit(1)
})
