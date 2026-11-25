/**
 * ota.admin.controller.ts — 发布侧入口（开发/CI/受控发布）
 *
 * 本期没有运营后台，发布走这几个接口。三档开口：
 *   1. `OTA_ADMIN_TOKEN` 已配置 → **始终**要求 `x-admin-token` 头，与 NODE_ENV 无关。
 *      这是例行发布用的形态：令牌在 .env 里，发布脚本带上头就能推包。
 *   2. 未配置 + `NODE_ENV=production` → 404 完全关闭。生产环境不该存在「任何人能给
 *      全部相框推固件」的入口，凭据没配就是没这个功能，而不是悄悄敞着。
 *   3. 未配置 + 非生产 → 保持原来的裸开口，本地联调与 e2e 不用配令牌。
 *
 * `DISABLE_DEV_STORAGE=true` 时同样关掉：这两个入口共用本地存储，
 * 关了一半等于发布出一个下载不了的包。
 */
import { Body, Controller, Get, HttpCode, Param, Post, Req } from '@nestjs/common'
import type { Request } from 'express'
import { createHash, timingSafeEqual } from 'node:crypto'
import { notFound, unauthorized } from '../common/http'
import { storageEnabled } from '../common/storage'
import { OtaService } from './ota.service'

@Controller('dev/ota/releases')
export class OtaAdminController {
  constructor(private readonly ota: OtaService) {}

  /** 建草稿 + 给上传票 */
  @Post()
  create(@Req() req: Request, @Body() body: unknown) {
    assertEnabled(req)
    return this.ota.createRelease(asInput(body))
  }

  /** 发布（校验对象实况后才放出去） */
  @Post(':id/publish')
  @HttpCode(200)
  publish(@Req() req: Request, @Param('id') id: string, @Body() body: unknown) {
    assertEnabled(req)
    const b = (body ?? {}) as Record<string, unknown>
    return this.ota.publish(id, b.rollout_pct)
  }

  /** 撤回：立刻不再下发，记录保留 */
  @Post(':id/yank')
  @HttpCode(200)
  yank(@Req() req: Request, @Param('id') id: string) {
    assertEnabled(req)
    return this.ota.yank(id)
  }

  @Get()
  list(@Req() req: Request) {
    assertEnabled(req)
    return this.ota.list()
  }
}

function asInput(body: unknown): Record<string, unknown> {
  if (!body || typeof body !== 'object' || Array.isArray(body)) return {}
  return body as Record<string, unknown>
}

/** 定长比较：先各自 sha256 再比，长度差异不落进计时侧信道 */
function tokenMatches(got: string, want: string): boolean {
  const a = createHash('sha256').update(got).digest()
  const b = createHash('sha256').update(want).digest()
  return timingSafeEqual(a, b)
}

function assertEnabled(req: Request) {
  // 存储侧必须可用，否则票面上的上传地址本身就是死的
  if (!storageEnabled()) {
    throw notFound('DEV_OTA_DISABLED', '发布入口仅在非生产的本地存储环境下可用')
  }

  const want = String(process.env.OTA_ADMIN_TOKEN || '')
  if (want) {
    const got = String(req.header('x-admin-token') || '')
    if (!got || !tokenMatches(got, want)) {
      throw unauthorized('ADMIN_TOKEN_REQUIRED', '发布需要 x-admin-token')
    }
    return
  }

  // 凭据没配：生产环境一律关死（404 不暴露端点存在性），非生产放行
  if (process.env.NODE_ENV === 'production') {
    throw notFound('DEV_OTA_DISABLED', '发布入口未配置 OTA_ADMIN_TOKEN，已关闭')
  }
}
