import { Body, Controller, Get, HttpCode, Param, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, DeviceGuard, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, optString, reqPositiveInt, reqUuid } from '../common/http'
import { asCommandResultReason } from '../household/household.types'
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

  /**
   * 设备回执：`result` 三态必填（缺省 displayed，与历史一致），`reason` 可选。
   *
   * `reason` 的**未知值一律当 null 而不是 400**：这条接口是固件的"回报"，
   * 打回 400 会让设备永远停在未 ack 状态（还会每 10 秒重投刷网络）。
   * 白名单唯一实现在 household.types.asCommandResultReason，与迁移里的 CHECK 逐字一致。
   */
  @Post('pending/:commandId/ack')
  @HttpCode(200)
  @UseGuards(DeviceGuard)
  ack(@Req() req: CtxRequest, @Param('commandId') commandId: string, @Body() body: unknown) {
    const ctx = ctxOf(req)
    const b = body === undefined ? {} : asObject(body)
    const raw = b.result
    let executionResult: 'displayed' | 'failed' | 'ignored' = 'displayed'
    if (raw === 'displayed' || raw === 'failed' || raw === 'ignored') {
      executionResult = raw
    } else if (raw !== undefined) {
      throw badRequest('INVALID_ARGUMENT', 'result 必须是 displayed、failed 或 ignored')
    }
    return this.commands.ack(
      ctx.deviceId!,
      ctx.householdId,
      commandId,
      executionResult,
      asCommandResultReason(b.reason)
    )
  }

  /** 小程序下发「当前展示哪张」：202 受理 */
  @Post(':deviceId/display')
  @HttpCode(202)
  @UseGuards(SessionGuard, MemberGuard)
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
