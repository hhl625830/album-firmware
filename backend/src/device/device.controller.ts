import { Body, Controller, HttpCode, Param, Post, Put, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, DeviceGuard, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, optString, reqString, reqUuid, requestIp } from '../common/http'
import { DeviceService } from './device.service'

/** 与 reqUuid 同一正则；这里校验的是 path param，不是 body 字段 */
const UUID_RE = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i

/** 名字上限。设备屏幕只有 4.3"，家里口语称呼 8 个汉字足够，留一倍余量 */
const NAME_MAX = 16

@Controller('v1/devices')
export class DeviceController {
  constructor(private readonly devices: DeviceService) {}

  /** 小程序生成 6 位配对码（家庭侧） */
  @Post('claim-code')
  @UseGuards(SessionGuard, MemberGuard)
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
   * 小程序扫码绑定（家庭侧，需登录）。设备可以还没联网。
   *
   * 与 `claim` 的区别：`claim` 由设备发起、要求 6 位码、必须先有网；这条由手机发起，
   * 归属直接来自会话，凭 BLE 读到的 sn（+ 一次性 nonce）当场定归属。
   * 跨户闸门在 service 里，与 `claim` 共用同一套判定。
   */
  @Post('bind-by-qr')
  @HttpCode(200)
  @UseGuards(SessionGuard, MemberGuard)
  bindByQr(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    return this.devices.bindByQr(
      {
        sn: reqString(b, 'sn', 64),
        nonce: optString(b, 'nonce', 32),
        fw: optString(b, 'fw', 32),
        name: optString(b, 'name', 32)
      },
      ctxOf(req).householdId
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

  /**
   * 给相框改名（小程序侧）。
   *
   * 用 PUT 而不是 PATCH：微信小程序的 `wx.request` 合法 method 只有
   * OPTIONS / GET / HEAD / POST / PUT / DELETE / TRACE / CONNECT —— **没有 PATCH**。
   * 接口按语义本该是 PATCH（部分更新），但客户端根本发不出来，只能选 PUT。
   * 资源是整台设备、只覆盖 name 一个字段，PUT 的幂等性也成立。
   */
  @Put(':deviceId')
  @HttpCode(200)
  @UseGuards(SessionGuard, MemberGuard)
  rename(@Req() req: CtxRequest, @Param('deviceId') deviceId: string, @Body() body: unknown) {
    if (!UUID_RE.test(deviceId)) throw badRequest('INVALID_ARGUMENT', 'deviceId 必须是 uuid')
    const b = asObject(body)
    /* 先放宽读入上限再 trim，否则「  16 个字  」这种带空格的合法名字会被判过长 */
    const name = reqString(b, 'name', 64).trim()
    if (!name) throw badRequest('INVALID_ARGUMENT', 'name 不能是空白')
    if (name.length > NAME_MAX) throw badRequest('INVALID_ARGUMENT', `name 最多 ${NAME_MAX} 个字`)
    return this.devices.rename(ctxOf(req).householdId, deviceId, name)
  }

  /** 解除绑定（小程序侧） */
  @Post(':deviceId/unbind')
  @HttpCode(200)
  @UseGuards(SessionGuard, MemberGuard)
  unbind(@Req() req: CtxRequest, @Param('deviceId') deviceId: string) {
    return this.devices.unbind(ctxOf(req).householdId, deviceId)
  }
}
