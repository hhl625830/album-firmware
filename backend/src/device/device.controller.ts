import { Body, Controller, HttpCode, Param, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, SessionGuard, ctxOf } from '../common/auth'
import { asObject, optString, reqString, reqUuid } from '../common/http'
import { DeviceService } from './device.service'

@Controller('v1/devices')
export class DeviceController {
  constructor(private readonly devices: DeviceService) {}

  /** 小程序生成 6 位配对码（家庭侧） */
  @Post('claim-code')
  @UseGuards(SessionGuard)
  claimCode(@Req() req: CtxRequest) {
    return this.devices.createClaimCode(ctxOf(req).householdId)
  }

  /** 设备凭码绑定（设备侧，无令牌）。响应含一次性 device_secret */
  @Post('claim')
  @HttpCode(200)
  claim(@Body() body: unknown) {
    const b = asObject(body)
    return this.devices.claim({
      code: reqString(b, 'code', 16),
      sn: optString(b, 'sn', 64),
      fw: optString(b, 'fw', 32),
      name: optString(b, 'name', 32)
    })
  }

  /**
   * 设备用长期凭据换访问令牌（设备侧，无令牌）。
   * 这是设备令牌 24h 到期后唯一的自救路径，漏了它相框第二天就黑屏。
   */
  @Post('token')
  @HttpCode(200)
  rotateToken(@Body() body: unknown) {
    const b = asObject(body)
    return this.devices.rotateToken({
      device_id: reqUuid(b, 'device_id'),
      secret: reqString(b, 'secret', 128)
    })
  }

  /** 解除绑定（小程序侧） */
  @Post(':deviceId/unbind')
  @HttpCode(200)
  @UseGuards(SessionGuard)
  unbind(@Req() req: CtxRequest, @Param('deviceId') deviceId: string) {
    return this.devices.unbind(ctxOf(req).householdId, deviceId)
  }
}
