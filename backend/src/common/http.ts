/**
 * http.ts — 统一错误体、trace、入参校验
 *
 * 错误体固定 {code, message, trace_id}（开发文档 §4.1），页面按 code 分支，不解析 message。
 */
import type { NextFunction, Request, Response } from 'express'
import { randomBytes } from 'node:crypto'
import { ArgumentsHost, Catch, ExceptionFilter, HttpException, Logger } from '@nestjs/common'

export class ApiError extends Error {
  constructor(
    readonly status: number,
    readonly code: string,
    message: string,
    readonly details?: unknown,
    /** 额外响应头（如 429 的 Retry-After）。由 ApiExceptionFilter 统一写回 */
    readonly headers?: Record<string, string>
  ) {
    super(message)
  }
}

export const badRequest = (code: string, msg: string) => new ApiError(400, code, msg)
export const unauthorized = (code = 'UNAUTHENTICATED', msg = '未登录或会话已过期') =>
  new ApiError(401, code, msg)
export const forbidden = (code = 'FORBIDDEN', msg = '无权访问该资源') => new ApiError(403, code, msg)
export const notFound = (code: string, msg: string) => new ApiError(404, code, msg)
export const conflict = (code: string, msg: string) => new ApiError(409, code, msg)
/**
 * 429。带 `retryAfterS` 时回 `Retry-After`：设备侧据此决定等多久再试，
 * 客户端也就不会拿固定 1s 的退避去撞墙。
 */
export const tooMany = (code = 'RATE_LIMITED', msg = '操作过于频繁，请稍后再试', retryAfterS?: number) =>
  new ApiError(429, code, msg, undefined, retryAfterS ? { 'Retry-After': String(Math.max(1, Math.ceil(retryAfterS))) } : undefined)

/**
 * 取客户端 IP（限流键）。
 *
 * 只信 express 的 `req.ip`：它是否采纳 `x-forwarded-for` 取决于 `trust proxy`，
 * 而那个开关是运维显式打开的（见 main.ts 的 TRUST_PROXY）。直接读 XFF 头等于让
 * 攻击者自己填 IP，限流就成了一张纸。
 */
export function requestIp(req: Request): string {
  const raw = String(req.ip || (req.socket && req.socket.remoteAddress) || '')
  // 双栈监听下 IPv4 会以 ::ffff:127.0.0.1 形式出现，归一化后再当键用
  const ip = raw.startsWith('::ffff:') ? raw.slice(7) : raw
  return ip || 'unknown'
}

/** trace 中间件：每个请求一个 id，回写响应头，便于把小程序报错和后端日志对上 */
export function traceMiddleware(req: Request & { traceId?: string }, res: Response, next: NextFunction) {
  const incoming = req.header('x-trace-id')
  const id = incoming && incoming.length <= 64 ? incoming : randomBytes(8).toString('hex')
  req.traceId = id
  res.setHeader('x-trace-id', id)
  next()
}

const httpAccessLogger = new Logger('http.access')

/**
 * 请求访问日志：真机联调时判断「请求有没有到后端」的唯一直接证据。
 *
 * 只记 path，不记 query：/dev/storage 的预签名 URL 带签名参数，整条打出来等于把
 * 临时上传/下载凭据写进日志。body 也不记（可能有语音/图片二进制）。
 */
export function requestLogMiddleware(req: Request & { traceId?: string }, res: Response, next: NextFunction) {
  const started = process.hrtime.bigint()
  res.on('finish', () => {
    const ms = Number(process.hrtime.bigint() - started) / 1e6
    httpAccessLogger.log(
      `${req.method} ${req.path} ${res.statusCode} ${ms.toFixed(1)}ms ip=${requestIp(req)} trace=${req.traceId || ''}`
    )
  })
  next()
}

@Catch()
export class ApiExceptionFilter implements ExceptionFilter {
  private readonly logger = new Logger('http')

  catch(exception: unknown, host: ArgumentsHost) {
    const ctx = host.switchToHttp()
    const req = ctx.getRequest<Request & { traceId?: string }>()
    const res = ctx.getResponse<Response>()
    const traceId = req.traceId || ''

    let status = 500
    let code = 'INTERNAL'
    let message = '服务暂时不可用'
    let details: unknown

    if (exception instanceof ApiError) {
      status = exception.status
      code = exception.code
      message = exception.message
      details = exception.details
    } else if (exception instanceof HttpException) {
      const body = exception.getResponse() as any
      status = exception.getStatus()
      code = status === 404 ? 'NOT_FOUND' : status === 400 ? 'INVALID_ARGUMENT' : 'HTTP_' + status
      message = typeof body === 'string' ? body : body.message || exception.message
    } else {
      const err = exception as Error
      this.logger.error(`${req.method} ${req.url} failed: ${err?.stack || err}`)
    }

    if (status >= 500) this.logger.error(`[${traceId}] ${code} ${req.method} ${req.url} ${message}`)

    if (exception instanceof ApiError && exception.headers) {
      for (const [k, v] of Object.entries(exception.headers)) res.setHeader(k, v)
    }

    res.status(status).json(
      details === undefined
        ? { code, message, trace_id: traceId }
        : { code, message, trace_id: traceId, details }
    )
  }
}

/* ================= 入参校验（手写，够用且不引入 class-validator 全家桶） ================= */

export function asObject(v: unknown, what = 'body'): Record<string, any> {
  if (!v || typeof v !== 'object' || Array.isArray(v)) throw badRequest('INVALID_ARGUMENT', `${what} 必须是对象`)
  return v as Record<string, any>
}

export function reqString(body: Record<string, any>, key: string, maxLen = 256): string {
  const v = body[key]
  if (typeof v !== 'string' || v.length === 0) throw badRequest('INVALID_ARGUMENT', `${key} 必填`)
  if (v.length > maxLen) throw badRequest('INVALID_ARGUMENT', `${key} 过长`)
  return v
}

export function optString(body: Record<string, any>, key: string, maxLen = 256): string | null {
  const v = body[key]
  if (v === undefined || v === null || v === '') return null
  if (typeof v !== 'string') throw badRequest('INVALID_ARGUMENT', `${key} 必须是字符串`)
  if (v.length > maxLen) throw badRequest('INVALID_ARGUMENT', `${key} 过长`)
  return v
}

export function reqPositiveInt(body: Record<string, any>, key: string, max: number): number {
  const v = body[key]
  if (typeof v !== 'number' || !Number.isInteger(v) || v <= 0 || v > max) {
    throw badRequest('INVALID_ARGUMENT', `${key} 必须是 1..${max} 的整数`)
  }
  return v
}

export function reqUuid(body: Record<string, any>, key: string): string {
  const v = reqString(body, key, 64)
  if (!/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(v)) {
    throw badRequest('INVALID_ARGUMENT', `${key} 必须是 uuid`)
  }
  return v
}

/** 递归查禁字段（§4.1：household_id 一律由会话派生，出现即 400） */
export function assertNoHouseholdId(value: unknown, depth = 0): void {
  if (!value || typeof value !== 'object' || depth > 6) return
  /*
   * 裸二进制直接返回：语音上行（`audio/wav`，最多 320KB）与固件上传的 body 是 Buffer，
   * `Object.entries(buffer)` 会为每个字节造一对 [下标, 数字] —— 实测 320KB 一次约 24ms，
   * 且每个请求都会在全局守卫里跑一遍（body + query 两次）。Buffer 没有「字段」，
   * 不可能携带 household_id，扫它只是白烧 CPU 与 GC。
   * 数组仍然递归（数组元素可以是对象）；这里只挡 Node 的 Buffer/typed array。
   */
  if (ArrayBuffer.isView(value)) return
  for (const [k, v] of Object.entries(value as Record<string, unknown>)) {
    if (k === 'household_id' || k === 'householdId') {
      throw badRequest('HOUSEHOLD_ID_FORBIDDEN', 'household_id 由会话派生，禁止出现在请求体')
    }
    assertNoHouseholdId(v, depth + 1)
  }
}
