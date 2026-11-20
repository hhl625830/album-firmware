/**
 * ota.controller.ts — 设备侧清单接口
 *
 * 只有一条：`GET /v1/ota/manifest?version_code=<N>&version=<串>`
 *
 * 「已是最新」回 **204 No Content**，不走错误体：这是设备每天都会命中的正常路径，
 * 用 4xx/5xx 表示会让固件侧的失败计数每天都在涨，真正出问题时反而看不出来。
 */
import { Controller, Get, Query, Req, Res, UseGuards } from '@nestjs/common'
import type { Response } from 'express'
import { CtxRequest, DeviceGuard, ctxOf } from '../common/auth'
import { unauthorized } from '../common/http'
import { OtaService } from './ota.service'

@Controller('v1/ota')
@UseGuards(DeviceGuard)
export class OtaController {
  constructor(private readonly ota: OtaService) {}

  @Get('manifest')
  async manifest(
    @Req() req: CtxRequest,
    @Query('version_code') versionCode: string,
    @Query('version') version: string,
    @Res({ passthrough: true }) res: Response
  ) {
    // 缺失/非法按 0 处理，交给 service 判「不发」而不是 400：
    // 设备侧固件版本串认不出来时也会带着 0 来问，回 400 只会让它每天记一次失败。
    const code = Number.parseInt(String(versionCode ?? ''), 10)
    const cur = Number.isFinite(code) ? code : 0

    const deviceId = ctxOf(req).deviceId
    if (!deviceId) {
      // 走到这里说明令牌里没有 did：比"没更新"更该被看见的是"这张票不对"
      throw unauthorized('DEVICE_TOKEN_INVALID', '设备令牌缺少设备标识')
    }

    const out = await this.ota.resolve(deviceId, cur, version ? String(version) : null)
    if (!out) {
      res.status(204)
      return
    }
    return out
  }
}
