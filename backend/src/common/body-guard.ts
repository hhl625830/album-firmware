/**
 * body-guard.ts — 全局禁止请求体出现 household_id（开发文档 §4.1 硬约束）
 *
 * 放在守卫里而不是各控制器里：漏一处就等于开了个跨户入口，集中拦一次最省心。
 */
import { CanActivate, ExecutionContext, Injectable } from '@nestjs/common'
import type { Request } from 'express'
import { assertNoHouseholdId } from './http'

@Injectable()
export class NoHouseholdIdGuard implements CanActivate {
  canActivate(context: ExecutionContext): boolean {
    const req = context.switchToHttp().getRequest<Request>()
    assertNoHouseholdId(req.body)
    assertNoHouseholdId(req.query)
    /*
     * 新端点 favorite 走 `/v1/assets/:assetId/favorite`，归属字段没有理由出现在
     * path 参数里；全局守卫补扫 params，避免将来有人加 `:household_id` 路由时漏网。
     * header 不扫：Authorization / X-Trace-Id 等是正常字段，自有鉴权链负责。
     */
    assertNoHouseholdId(req.params)
    return true
  }
}
