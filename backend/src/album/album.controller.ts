/**
 * album.controller.ts — A03 规则相册 HTTP 入口
 *
 * household_id 一律从会话派生；请求体出现 household_id 由全局 NoHouseholdIdGuard 拒绝。
 * 只暴露 6 个固定模板：没有规则编辑器、没有相册创建入口、没有地点 / 补录接口。
 */
import { Body, Controller, Get, Param, Post, Query, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest, reqUuid } from '../common/http'
import { AlbumService } from './album.service'
import { AlbumConfigInput, isTemplateId } from './album.types'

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
    @Query('limit') limit?: string
  ) {
    this.mustTemplate(templateId)
    return this.albums.items(
      ctxOf(req).householdId,
      templateId,
      cursor || null,
      limit === undefined ? Number.NaN : this.mustLimit(limit)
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
}
