import { Body, Controller, Delete, Post, Req, UseGuards } from '@nestjs/common'
import { CtxRequest, MemberGuard, SessionGuard, ctxOf } from '../common/auth'
import { asObject, badRequest } from '../common/http'
import { GeoService } from './geo.service'

/**
 * POST /v1/geo/reverse
 *
 * 只接受登录用户；坐标仅用于本次请求，不落库。
 * 失败返回空地名（200），不阻断上传链路。
 */
@Controller('v1/geo')
@UseGuards(SessionGuard, MemberGuard)
export class GeoController {
  constructor(private readonly geo: GeoService) {}

  @Post('reverse')
  reverse(@Body() body: unknown) {
    const b = asObject(body)
    const lat = Number(b.lat)
    const lng = Number(b.lng)
    if (!Number.isFinite(lat) || lat < -90 || lat > 90) {
      throw badRequest('INVALID_ARGUMENT', 'lat 必须是 -90..90 的数字')
    }
    if (!Number.isFinite(lng) || lng < -180 || lng > 180) {
      throw badRequest('INVALID_ARGUMENT', 'lng 必须是 -180..180 的数字')
    }
    return this.geo.reverse(lat, lng)
  }

  /** 关闭地点索引：清空本户粗地名；不触碰照片与坐标（本来就没有坐标） */
  @Delete('places')
  clearPlaces(@Req() req: CtxRequest) {
    return this.geo.clearPlaces(ctxOf(req).householdId)
  }
}
