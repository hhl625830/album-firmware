import { Body, Controller, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, optString, reqString } from '../common/http'
import { Layer, isLayer } from '../common/storage'
import { UploadService } from './upload.service'

function parseLayers(raw: unknown): { layer: Layer; width: number; height: number }[] {
  if (!Array.isArray(raw) || raw.length === 0) throw badRequest('INVALID_ARGUMENT', 'layers 必填')
  return raw.map((item) => {
    const l = asObject(item, 'layers[]')
    if (!isLayer(l.layer)) throw badRequest('INVALID_ARGUMENT', 'layers[].layer 非法')
    const width = Number(l.width)
    const height = Number(l.height)
    if (!Number.isInteger(width) || !Number.isInteger(height) || width <= 0 || height <= 0) {
      throw badRequest('INVALID_ARGUMENT', 'layers[].width/height 必须是正整数')
    }
    return { layer: l.layer as Layer, width, height }
  })
}

@Controller('v1/uploads')
@UseGuards(SessionGuard, MemberGuard)
export class UploadController {
  constructor(private readonly uploads: UploadService) {}

  @Post('tickets')
  tickets(@Req() req: CtxRequest, @Body() body: unknown) {
    const b = asObject(body)
    const bytes = Number(b.bytes)
    if (!Number.isFinite(bytes) || bytes <= 0 || bytes > 64 * 1024 * 1024) {
      throw badRequest('INVALID_ARGUMENT', 'bytes 不合法')
    }
    const ctx = ctxOf(req)
    let clientEpoch: number | null = null
    if (b.client_epoch !== undefined && b.client_epoch !== null) {
      const n = Number(b.client_epoch)
      if (!Number.isSafeInteger(n) || n < 0) {
        throw badRequest('INVALID_ARGUMENT', 'client_epoch 必须是非负整数')
      }
      clientEpoch = n
    }
    return this.uploads.createTickets(
      ctx.householdId,
      {
        filename: optString(b, 'filename', 255),
        content_sha256: reqString(b, 'content_sha256', 64),
        bytes,
        captured_at: optString(b, 'captured_at', 40),
        layers: parseLayers(b.layers),
        // A02 可选元数据：不传就不加键/不写列，既有票据请求体逐字节不变
        media_type: optString(b, 'media_type', 80),
        perceptual_hash: optString(b, 'perceptual_hash', 16),
        // V1.6：可选粗地名；checkPlace 会拒绝任何经纬度字段
        place: b.place,
        // V1.8 P1-3：拍摄偏移。缺失就不写键；checkOffsetMin 负责 -840..840 整数校验
        captured_at_offset_min: b.captured_at_offset_min,
        // V1.7 P0-3：隐私水位；服务端写入闸据此裁决（旧水位 → place_ignored）
        client_epoch: clientEpoch
      },
      // 上传者：只来自会话令牌，仅溯源用（永不参与授权，规则 R3）
      ctx.userId ?? null
    )
  }
}
