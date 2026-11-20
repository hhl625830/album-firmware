import { Body, Controller, Get, HttpCode, Param, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, DeviceGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, optString, reqPositiveInt, reqUuid } from '../common/http'
import { CommandService } from './command.service'

/** 路由仍在 /v1/devices 下（契约如此），实现归 command 模块 */
@Controller('v1/devices')
export class CommandController {
  constructor(private readonly commands: CommandService) {}

  /** 设备拉取待执行命令 */
  @Get('pending')
  @UseGuards(DeviceGuard)
  pending(@Req() req: CtxRequest) {
    const ctx = ctxOf(req)
    return this.commands.pending(ctx.deviceId!, ctx.householdId)
  }

  @Post('pending/:commandId/ack')
  @HttpCode(200)
  @UseGuards(DeviceGuard)
  ack(@Req() req: CtxRequest, @Param('commandId') commandId: string) {
    const ctx = ctxOf(req)
    return this.commands.ack(ctx.deviceId!, ctx.householdId, commandId)
  }

  /** 小程序下发「当前展示哪张」：202 受理 */
  @Post(':deviceId/display')
  @HttpCode(202)
  @UseGuards(SessionGuard)
  display(@Req() req: CtxRequest, @Param('deviceId') deviceId: string, @Body() body: unknown) {
    const b = asObject(body)
    const ttl = b.ttl_s === undefined ? undefined : reqPositiveInt(b, 'ttl_s', 7 * 24 * 3600)
    return this.commands.display(ctxOf(req).householdId, deviceId, {
      asset_id: reqUuid(b, 'asset_id'),
      display_policy: optString(b, 'display_policy', 32) || 'single',
      ttl_s: ttl,
      turn_id: optString(b, 'turn_id', 64)
    })
  }
}
