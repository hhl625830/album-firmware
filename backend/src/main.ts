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
import { attestAiService, logAttestation } from './common/ai-attest'
import { assertSecureConfig, checkConfig, isProduction, providerModes } from './common/config'
import { Db, migrate } from './common/db'
import { ApiExceptionFilter, requestLogMiddleware, traceMiddleware } from './common/http'

dotenv.config({ path: process.env.ENV_FILE || path.resolve(__dirname, '../.env') })

async function bootstrap() {
  const logger = new Logger('bootstrap')
  const port = Number(process.env.PORT || 8000)

  /*
   * 配置体检放在最前面：密钥不达标就不该建 DB 连接、更不该 listen。
   * 生产环境直接抛（catch 里 exit 1）；非生产把「本会被拦下」的问题打成 warn，
   * 让本地联调知道自己在用示例密钥 —— 但别拦住 e2e。
   */
  assertSecureConfig()
  for (const issue of checkConfig({ ...process.env, NODE_ENV: 'production' })) {
    if (issue.key === 'JWT_SECRET' || issue.key === 'STORAGE_SECRET' || issue.key === 'ASR_MODE') {
      logger.warn(`[insecure] ${issue.key} 未达生产标准（非生产环境下放行）：${issue.message}`)
    }
  }

  /*
   * 演示档声明：一旦 `ALLOW_MOCK_PROVIDERS=true`，ASR 就真的是一句话的桩。
   * 必须在启动日志里喊出来（而不是只写在 .env 注释里）—— 这类状态最危险的形态是
   * 「没有人知道它在跑桩」，第二危险的是「知道的人已经离职」。
   */
  const modes = providerModes()
  if (modes.asr === 'mock') {
    logger.warn(
      `asr_mock_declared declared=${modes.declared_mock} —— 语音检索不读音频内容，` +
        `无论说什么都返回同一句；X-Mock-Transcript 头在 production 下已被忽略`
    )
  }

  /*
   * 跨服务供应商一致性：后端配了 http/real 不等于 ai-service 真的接了供应商。
   * 生产环境下「配置 real、实际 mock」直接拒绝启动（静默撒谎，指标上看不出来）；
   * 不可达只记 ERROR —— 降级是诚实的，且不该让两个服务互相等待启动。
   */
  const needsAttest =
    modes.asr === 'http' ||
    modes.index === 'real' ||
    String(process.env.LABEL_ENABLED || 'false').trim().toLowerCase() === 'true'
  if (needsAttest) {
    const att = await attestAiService()
    logAttestation(att, logger)
    const mismatch = att.problems.filter((p) => p.startsWith('PROVIDER_MISMATCH'))
    if (isProduction() && mismatch.length > 0) {
      throw new Error(
        `ai-service 仍在跑 mock 供应商，拒绝以「真供应商」身份启动：\n  · ${mismatch.join('\n  · ')}\n` +
          `改 ai-service 的 .env（ASR_PROVIDER / SEARCH_PROVIDER / VLM_PROVIDER + BASE_URL + API_KEY）后重启它。`
      )
    }
  }

  const app = await NestFactory.create(AppModule, { bodyParser: true, logger: ['error', 'warn', 'log'] })
  app.enableShutdownHooks()

  /*
   * 配对限流按来源 IP 计数（device/claim-throttle.ts），所以「IP 是谁」必须可信。
   * 默认**不**信任 x-forwarded-for：直连部署时客户端可以自己填这个头，等于自选限流键。
   * 只有放在会覆盖该头的反代（Caddy/Nginx）后面时才显式打开 TRUST_PROXY。
   */
  if (/^(1|true|yes)$/i.test(String(process.env.TRUST_PROXY || ''))) {
    app.getHttpAdapter().getInstance().set('trust proxy', true)
  }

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
  app.use(requestLogMiddleware)
  app.useGlobalFilters(new ApiExceptionFilter())

  const db = app.get(Db)
  if (String(process.env.AUTO_MIGRATE || 'true') === 'true') {
    const applied = await migrate(db, (m) => logger.log(m))
    logger.log(applied.length ? `迁移完成：${applied.join(', ')}` : '迁移已是最新')
  }

  const server = await app.listen(port, process.env.HOST || '0.0.0.0')

  /*
   * 相框端 pending 是 10s 一轮的 keep-alive 轮询（app_net/http_slot 一任务一条连接），
   * 而 Node 默认 keepAliveTimeout=5s 会在两次轮询之间把空闲连接关掉，设备复用死连接
   * 就会 read_fail 刷屏。把服务端空闲窗口抬到轮询周期之上，连接不再被服务端先掐。
   * headersTimeout 必须 > keepAliveTimeout（Node 自身约束）。
   */
  server.keepAliveTimeout = 30_000
  server.headersTimeout = 31_000

  logger.log(`listening on ${port} · db=${process.env.DB_DRIVER || 'auto'} · storage=${process.env.STORAGE_DRIVER || 'local'}`)
}

bootstrap().catch((err) => {
  // 启动失败必须非零退出，否则容器编排会以为进程健康
  console.error('[bootstrap] 启动失败', err)
  process.exit(1)
})
