/**
 * album.controller.ts — A03 规则相册 HTTP 入口
 *
 * household_id 一律从会话派生；请求体出现 household_id 由全局 NoHouseholdIdGuard 拒绝。
 * 只暴露 6 个固定模板：没有规则编辑器、没有相册创建入口、没有地点 / 补录接口。
 */
import { Body, Controller, Get, Param, Post, Query, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, reqUuid } from '../common/http'
import { TZ_OFFSET_MAX, TZ_OFFSET_MIN } from './album.config'
import { AlbumService } from './album.service'
import { AlbumConfigInput, AlbumItemsInput, isTemplateId } from './album.types'

@Controller('v1/albums')
@UseGuards(SessionGuard, MemberGuard)
export class AlbumController {
  constructor(private readonly albums: AlbumService) {}

  @Get('templates')
  templates(@Req() req: CtxRequest) {
    return this.albums.templates(ctxOf(req).householdId)
  }

  @Get(':templateId/items')
  items(
    @Req() req: CtxRequest,
    @Param('templateId') templateId: string,
    @Query('cursor') cursor?: string,
    @Query('limit') limit?: string,
    @Query('tz_offset_min') tzOffsetMin?: string
  ) {
    this.mustTemplate(templateId)
    const input: AlbumItemsInput = { tz_offset_min: this.mustTzOffset(tzOffsetMin) }
    return this.albums.items(
      ctxOf(req).householdId,
      templateId,
      cursor || null,
      limit === undefined ? Number.NaN : this.mustLimit(limit),
      input
    )
  }

  @Post(':templateId/config')
  config(@Req() req: CtxRequest, @Param('templateId') templateId: string, @Body() body: unknown) {
    this.mustTemplate(templateId)
    const b = asObject(body)
    if (typeof b.enabled !== 'boolean') {
      throw badRequest('INVALID_ARGUMENT', 'enabled 必须是 boolean')
    }
    const input: AlbumConfigInput = { enabled: b.enabled }
    if (Object.prototype.hasOwnProperty.call(b, 'main_asset_id')) {
      input.main_asset_id = b.main_asset_id === null ? null : reqUuid(b, 'main_asset_id')
    }
    return this.albums.config(ctxOf(req).householdId, templateId, input)
  }

  private mustTemplate(value: string): void {
    if (!isTemplateId(value)) throw badRequest('INVALID_TEMPLATE', '未知的规则视图')
  }

  private mustLimit(value: string): number {
    const n = Number(value)
    if (!Number.isInteger(n) || n <= 0) throw badRequest('INVALID_ARGUMENT', 'limit 必须是正整数')
    return n
  }

  /** tz_offset_min 可选；越界或非整数一律 400（与 upload.tickets 同一区间常量） */
  private mustTzOffset(value: string | undefined): number | null {
    if (value === undefined || value === '') return null
    const n = Number(value)
    if (!Number.isInteger(n) || n < TZ_OFFSET_MIN || n > TZ_OFFSET_MAX) {
      throw badRequest(
        'INVALID_ARGUMENT',
        `tz_offset_min 必须是 ${TZ_OFFSET_MIN}..${TZ_OFFSET_MAX} 的整数`
      )
    }
    return n
  }
}
