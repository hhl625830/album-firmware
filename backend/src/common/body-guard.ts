/**
 * body-guard.ts — 全局禁止请求出现 household_id（开发文档 §4.1 硬约束）
 *
 * 放在守卫里而不是各控制器里：漏一处就等于开了个跨户入口，集中拦一次最省心。
 *
 * 扫描面：body / query / params / **header**。
 * header 也要扫，是因为验收口径是"**出现即 400**"，而不是"只要没被采纳就行"。
 * 只做后者时，一个把 household_id 放进请求头的客户端会"看起来正常"——
 * 它确实没拿到别人的数据（归属只来自令牌），但它也永远不知道自己发的东西是错的，
 * 而下一个接口如果顺手读了 header，这条红线就没了。宁可当场 400 教它改。
 */
import { CanActivate, ExecutionContext, Injectable } from '@nestjs/common'
import type { Request } from 'express'
import { assertNoHouseholdId, badRequest } from './http'

/**
 * HTTP 头名在 Node 里已被统一成小写；两种常见写法都拦：
 *   household_id（下划线，与 body 字段同名） / householdid（连写，某些客户端会这么传）。
 * 不做全模糊匹配（例如 `x-household-id`）：那是另一种合法用法，属于另一个判据，
 * 在这里一刀切会把 `X-Household-Id` 这类无关头也打成 400，反而制造误伤。
 */
const HOUSEHOLD_HEADER_KEYS = ['household_id', 'householdid']

@Injectable()
export class NoHouseholdIdGuard implements CanActivate {
  canActivate(context: ExecutionContext): boolean {
    const req = context.switchToHttp().getRequest<Request>()
    assertNoHouseholdId(req.body)
    assertNoHouseholdId(req.query)
    /*
     * 新端点 favorite 走 `/v1/assets/:assetId/favorite`，归属字段没有理由出现在
     * path 参数里；全局守卫补扫 params，避免将来有人加 `:household_id` 路由时漏网。
     */
    assertNoHouseholdId(req.params)

    const headers = (req.headers || {}) as Record<string, unknown>
    for (const key of HOUSEHOLD_HEADER_KEYS) {
      if (headers[key] !== undefined) {
        throw badRequest('HOUSEHOLD_ID_FORBIDDEN', 'household_id 由会话派生，禁止出现在请求头')
      }
    }
    return true
  }
}
