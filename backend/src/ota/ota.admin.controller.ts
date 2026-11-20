/**
 * ota.admin.controller.ts — 发布侧入口（仅开发/CI）
 *
 * 本期没有运营后台，发布走这四个接口。生产上换成后台页面时，把这四个接口
 * 挪到带管理员鉴权的控制器里即可，service 不用改。
 *
 * DISABLE_DEV_STORAGE=true 时一并关掉：这两个入口共用本地存储，
 * 关了一半等于发布出一个下载不了的包。
 */
import { Body, Controller, Get, HttpCode, Param, Post } from '@nestjs/common'
import { notFound } from '../common/http'
import { storageEnabled } from '../common/storage'
import { OtaService } from './ota.service'

@Controller('dev/ota/releases')
export class OtaAdminController {
  constructor(private readonly ota: OtaService) {}

  /** 建草稿 + 给上传票 */
  @Post()
  create(@Body() body: unknown) {
    assertEnabled()
    return this.ota.createRelease(asInput(body))
  }

  /** 发布（校验对象实况后才放出去） */
  @Post(':id/publish')
  @HttpCode(200)
  publish(@Param('id') id: string, @Body() body: unknown) {
    assertEnabled()
    const b = (body ?? {}) as Record<string, unknown>
    return this.ota.publish(id, b.rollout_pct)
  }

  /** 撤回：立刻不再下发，记录保留 */
  @Post(':id/yank')
  @HttpCode(200)
  yank(@Param('id') id: string) {
    assertEnabled()
    return this.ota.yank(id)
  }

  @Get()
  list() {
    assertEnabled()
    return this.ota.list()
  }
}

function asInput(body: unknown): Record<string, unknown> {
  if (!body || typeof body !== 'object' || Array.isArray(body)) return {}
  return body as Record<string, unknown>
}

function assertEnabled() {
  // 三道都要过：存储驱动是本地、dev 入口没被显式关掉、且不是生产环境。
  // 第三条不能省 —— 生产上用一块挂载盘跑 local 驱动是可能的，那时前两条都会放行，
  // 而「任何人能往全量设备推一个固件」不该有任何配置上的巧合余地。
  if (
    process.env.NODE_ENV === 'production' ||
    !storageEnabled()
  ) {
    throw notFound('DEV_OTA_DISABLED', '发布入口仅在非生产的本地存储环境下可用')
  }
}
