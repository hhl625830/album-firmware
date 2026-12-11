import {
  Body,
  Controller,
  Delete,
  Get,
  Param,
  Post,
  Query,
  Req,
  UseGuards
} from '@nestjs/common'
import { CtxRequest, DeviceGuard, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, notFound, optString, reqString } from '../common/http'
import { Layer, isLayer } from '../common/storage'
import { AssetService } from './asset.service'

/**
 * caption 在 Controller 侧只做「防超大 body」的粗闸门，不是语义上限：
 * 语义上限（200 码点）唯一实现在 search/label-text.ts。
 * 这里给 400 而不是 200，是因为 optString 按 UTF-16 code unit 计长，
 * 而 label-text 按码点计 —— 200 个 emoji 是 400 个 unit，用 200 会把合法 caption 误杀，
 * 等于把「两处口径」重新引进门。判长度只留在那一处。
 */
const CAPTION_RAW_MAX = 400

@Controller('v1/assets')
export class AssetController {
  constructor(private readonly assets: AssetService) {}

  /** 资产列表（游标，不用 offset） */
  @Get()
  @UseGuards(SessionGuard, MemberGuard)
  list(@Req() req: CtxRequest, @Query('limit') limit?: string, @Query('cursor') cursor?: string) {
    const n = limit === undefined ? 20 : Number(limit)
    if (!Number.isInteger(n) || n <= 0 || n > 50) throw badRequest('INVALID_ARGUMENT', 'limit 必须是 1..50')
    return this.assets.list(ctxOf(req).householdId, n, cursor || null)
  }

  @Delete(':assetId')
  @UseGuards(SessionGuard, MemberGuard)
  remove(@Req() req: CtxRequest, @Param('assetId') assetId: string) {
    return this.assets.remove(ctxOf(req).householdId, assetId)
  }

  /** 三层 PUT 完成后回填 etags；服务端按对象实况校验。可选 caption/tags 一并落 search_text */
  @Post(':assetId/confirm')
  @UseGuards(SessionGuard, MemberGuard)
  confirm(@Req() req: CtxRequest, @Param('assetId') assetId: string, @Body() body: unknown) {
    const b = asObject(body)
    const etags = asObject(b.etags, 'etags')
    return this.assets.confirm(ctxOf(req).householdId, assetId, {
      upload_id: reqString(b, 'upload_id', 64),
      etags: {
        L0: optString(etags, 'L0', 80) || '',
        L1: optString(etags, 'L1', 80) || '',
        L2: optString(etags, 'L2', 80) || ''
      },
      // tags 原样透传（unknown）：类型校验只有 label-text.ts 一处，这里再判一次就会分叉
      caption: optString(b, 'caption', CAPTION_RAW_MAX),
      tags: b.tags,
      // A02：不传就保留票据阶段的值；格式校验在 asset.service（唯一口径）
      media_type: optString(b, 'media_type', 80),
      perceptual_hash: optString(b, 'perceptual_hash', 16)
    })
  }

  /**
   * 收藏状态的唯一写者。body 只接受显式 boolean：
   * 漏传 / 传字符串都报 400，避免 undefined 被 SQL 写成 null 破坏 NOT NULL 契约。
   */
  @Post(':assetId/favorite')
  @UseGuards(SessionGuard, MemberGuard)
  favorite(@Req() req: CtxRequest, @Param('assetId') assetId: string, @Body() body: unknown) {
    const b = asObject(body)
    if (typeof b.favorite !== 'boolean') {
      throw badRequest('INVALID_ARGUMENT', 'favorite 必须是 boolean')
    }
    return this.assets.favorite(ctxOf(req).householdId, assetId, b.favorite)
  }

  /** 重排索引：failed/ready → queued，交 IndexerService 重跑（真模式用） */
  @Post(':assetId/reindex')
  @UseGuards(SessionGuard, MemberGuard)
  reindex(@Req() req: CtxRequest, @Param('assetId') assetId: string) {
    return this.assets.reindex(ctxOf(req).householdId, assetId)
  }

  /** 设备换短时效 GET 凭证（≤15min） */
  @Get(':assetId/download-url')
  @UseGuards(DeviceGuard)
  downloadUrl(@Req() req: CtxRequest, @Param('assetId') assetId: string, @Query('layer') layer?: string) {
    const l = layer || 'L1'
    if (!isLayer(l)) throw notFound('LAYER_NOT_FOUND', '未知层')
    return this.assets.downloadUrl(ctxOf(req).householdId, assetId, l as Layer)
  }
}
