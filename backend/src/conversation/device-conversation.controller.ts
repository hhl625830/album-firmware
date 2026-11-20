/**
 * device-conversation.controller.ts — 设备侧检索入口（相框语音 / 按键）
 *
 * 为什么单独开一条路由，而不是让设备去调 /v1/dialog/query：
 *   那条接口是 **SessionGuard**（小程序会话令牌）。设备只有 Device 令牌，
 *   换一种令牌去调同一个入口等于把两种鉴权混成一个守卫，谁都能试探对方。
 *
 * 语义与小程序入口**完全一致**（同一 service 方法、同一 result 形状），
 * 只有「谁问的」不同：household 由设备令牌派生，user_id 为空、device_id 落列。
 * 设备侧只读 result.items 的 asset_id 与本轮 status，不看 thumb_url。
 */
import { Body, Controller, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, DeviceGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, optString, reqString } from '../common/http'
import { ConversationService } from './conversation.service'

@Controller('v1/devices/dialog')
@UseGuards(DeviceGuard)
export class DeviceConversationController {
  constructor(private readonly conversation: ConversationService) {}

  @Post('query')
  query(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const text = reqString(b, 'text', 512)
    const topK = b.top_k === undefined ? 5 : Number(b.top_k)
    if (!Number.isInteger(topK) || topK < 1 || topK > 10) {
      throw badRequest('INVALID_ARGUMENT', 'top_k 必须是 1..10')
    }
    // 只做校验，不参与任何分支：ASR 前置在设备侧，云端拿到的一律是文本
    const modality = optString(b, 'input_modality', 16) || 'voice'
    if (modality !== 'voice' && modality !== 'text') {
      throw badRequest('INVALID_ARGUMENT', 'input_modality 只能是 voice / text')
    }
    const ctx = ctxOf(req)
    return this.conversation.queryFromDevice(ctx.householdId, ctx.deviceId!, text, topK, modality)
  }
}
