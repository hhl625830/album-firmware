/**
 * idempotency.ts — 写接口幂等（开发文档 §4.1）
 *
 * 语义：同一个 Idempotency-Key 重放，返回首次结果，不重复执行副作用。
 * 仅对非 GET 生效；未带 key 时默认放行（STRICT_IDEMPOTENCY=true 则 400）。
 *
 * 并发同 key：先占坑（INSERT ON CONFLICT DO NOTHING）。占不到说明另一条在途，
 * 直接 409 让客户端稍后重试 —— 比两个请求都执行、再互相覆盖 body 安全。
 *
 * 但「在途」必须有时限：进程在占坑与落盘之间被 SIGTERM，status 会永久停在 NULL，
 * 该 key 从此每次都 409（客户端只能换 key，幂等于失效）。超过
 * IDEMPOTENCY_IN_FLIGHT_S（默认 60s）的记录允许被后续请求原子接管，
 * 接管时刷新 created_at，避免第二个重试者立刻再抢一次。
 */
import {
  CallHandler,
  ExecutionContext,
  Injectable,
  NestInterceptor
} from '@nestjs/common'
import { from, Observable, throwError } from 'rxjs'
import { catchError, map, mergeMap } from 'rxjs/operators'
import { Db } from './db'
import { conflict, forbidden } from './http'
import type { CtxRequest } from './auth'

const WRITE_METHODS = new Set(['POST', 'PUT', 'PATCH', 'DELETE'])
const IN_FLIGHT_S = Math.max(1, Math.floor(Number(process.env.IDEMPOTENCY_IN_FLIGHT_S) || 60))

@Injectable()
export class IdempotencyInterceptor implements NestInterceptor {
  constructor(private readonly db: Db) {}

  async intercept(context: ExecutionContext, next: CallHandler): Promise<Observable<unknown>> {
    const req = context.switchToHttp().getRequest<CtxRequest>()
    const res = context.switchToHttp().getResponse()
    if (!WRITE_METHODS.has(req.method)) return next.handle()

    const key = req.header('idempotency-key')
    // 公开接口（登录、设备凭码绑定）没有 household 上下文，幂等表按户分片存不进去，直接放行
    if (!req.ctx) return next.handle()
    if (!key) {
      if (String(process.env.STRICT_IDEMPOTENCY) === 'true') {
        throw forbidden('IDEMPOTENCY_KEY_REQUIRED', '写接口必须带 Idempotency-Key')
      }
      return next.handle()
    }
    if (key.length > 128) throw forbidden('IDEMPOTENCY_KEY_TOO_LONG', 'Idempotency-Key 过长')

    const householdId = req.ctx.householdId
    const claimed = await this.db.query(
      `INSERT INTO idempotency_keys (household_id, key, method, path)
       VALUES ($1, $2, $3, $4) ON CONFLICT DO NOTHING RETURNING key`,
      [householdId, key, req.method, req.path]
    )

    if (claimed.length === 0) {
      const prev = await this.db.one<{ status: number | null; body: any; created_at: Date }>(
        'SELECT status, body, created_at FROM idempotency_keys WHERE household_id = $1 AND key = $2',
        [householdId, key]
      )
      if (prev && prev.status !== null && prev.body !== null) return from([prev.body])

      /* 接管条件全部写在一条 UPDATE 的 WHERE 里：多个重试者同时来也只能有一个成功，
         且只有 status 仍为 NULL（原请求没落盘）才允许接管，不能覆盖已完成的结果。 */
      const taken = await this.db.query(
        `UPDATE idempotency_keys
            SET method = $3, path = $4, status = NULL, body = NULL, created_at = now()
          WHERE household_id = $1 AND key = $2 AND status IS NULL
            AND created_at < now() - ($5 || ' seconds')::interval
          RETURNING key`,
        [householdId, key, req.method, req.path, String(IN_FLIGHT_S)]
      )
      if (taken.length === 0) {
        throw conflict('IDEMPOTENT_IN_FLIGHT', '相同 Idempotency-Key 的请求正在处理中')
      }
    }

    return next.handle().pipe(
      mergeMap((body) =>
        from(this.save(householdId, key, res.statusCode || 200, body)).pipe(map(() => body))
      ),
      catchError((err) => {
        // 失败也落盘，重放要拿到同样的失败，而不是重新执行一次
        void this.save(householdId, key, err?.status || 500, {
          code: err?.code || 'INTERNAL',
          message: err?.message || '服务暂时不可用'
        })
        return throwError(() => err)
      })
    )
  }

  private async save(householdId: string, key: string, status: number, body: unknown) {
    try {
      await this.db.query(
        'UPDATE idempotency_keys SET status = $3, body = $4 WHERE household_id = $1 AND key = $2',
        [householdId, key, status, JSON.stringify(body ?? null)]
      )
    } catch {
      // 幂等表写失败不能影响已经成功的业务响应，只丢重放能力
    }
  }
}
