import { Body, Controller, HttpCode, Param, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, DeviceGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, optString, reqString, reqUuid, requestIp } from '../common/http'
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
  claim(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    return this.devices.claim(
      {
        code: reqString(b, 'code', 16),
        sn: optString(b, 'sn', 64),
        fw: optString(b, 'fw', 32),
        name: optString(b, 'name', 32)
      },
      // 限流键：public 接口没有身份，只能按来源 IP 计数（TRUST_PROXY 时取真实客户端）
      requestIp(req)
    )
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

  /**
   * 设备端自助解绑（长按屏幕 → 确认后由相框自己发起）。
   *
   * 为什么必须有这条：设备绑定到某个微信号之后，只有那个账号能在小程序里「移除相框」。
   * 一旦那个账号不在（家人代绑、二手转让），设备就永远回不到配对页 —— 这是产品死结。
   * 设备令牌本身就是「我是这台机器」的证明，所以它有权解除自己的绑定。
   *
   * 幂等：设备在弱网下会重试，已解绑再调一次仍返回 200。
   */
  @Post('self-unbind')
  @HttpCode(200)
  @UseGuards(DeviceGuard)
  selfUnbind(@Req() req: CtxRequest) {
    return this.devices.selfUnbind(ctxOf(req).deviceId as string)
  }

  /** 解除绑定（小程序侧） */
  @Post(':deviceId/unbind')
  @HttpCode(200)
  @UseGuards(SessionGuard)
  unbind(@Req() req: CtxRequest, @Param('deviceId') deviceId: string) {
    return this.devices.unbind(ctxOf(req).householdId, deviceId)
  }
}
