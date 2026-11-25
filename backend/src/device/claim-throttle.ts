/**
 * claim-throttle.ts — 配对码猜解的入口闸门
 *
 * 为什么必须有这一层：`POST /v1/devices/claim` 是无令牌的公开接口，而配对码只有 6 位
 * 数字（1e6 空间）。没有限流时，一次命中就是**灾难性**的 —— 命中一个真实且未使用的码，
 * 调用方会以自己编的 SN 在受害家庭里新建一台设备，并当场拿到 device_secret。
 * 这不是「泄露一点信息」，而是直接拿到别人家的读写权。
 *
 * 两道闸门：
 *   1. 每 IP：默认 5 次失败 / **60 秒**。窗口必须与固件的 60s 锁（PAIR_LOCK_MS）对齐 ——
 *      固件收到 429 只锁 60 秒然后拿同一个码重试，如果这里窗口是 10 分钟，
 *      用户手滑 5 次就会被卡在「一直 429」里十分钟，而且屏幕上没有任何解释。
 *   2. 全局：默认 60 次失败 / 600 秒。这一道才是真正的天花板，防换 IP 的分布式猜解：
 *      10 分钟内总共只能试 60 个码，命中概率 6e-5；即使持续攻击一年，
 *      期望命中次数也是个位数（见部署清单 §9 的残余风险说明）。
 *
 * 两道的分工：单 IP 那道管「别让一个人猛敲」，所以要短、要好恢复；
 * 全局那道管「总量」，所以要长。
 *
 * 为什么用「失败才计数」而不是「请求就计数」：配对页会重试（弱网、用户看错提示），
 * 按请求计数会把正常用户挡在门外；按结果计数才对应「猜错了几次」。
 * 但入口仍然先占位（见 FixedWindowLimiter 头注释），成功后立即退还。
 */
import { ApiError, tooMany } from '../common/http'
import { FixedWindowLimiter } from '../common/rate-limit'

const PER_IP_WINDOW_S = Number(process.env.CLAIM_WINDOW_S || 60)
const PER_IP_FAILS = Number(process.env.CLAIM_MAX_FAILS || 5)
const GLOBAL_WINDOW_S = Number(process.env.CLAIM_GLOBAL_WINDOW_S || 600)
const GLOBAL_FAILS = Number(process.env.CLAIM_GLOBAL_FAILS || 60)

/** 只有「码不对/码已用/码过期」算猜错；5xx、数据库故障不该记在用户头上 */
function isGuessFailure(e: unknown): boolean {
  if (!(e instanceof ApiError)) return false
  return e.status === 404 || e.status === 409
}

export class ClaimThrottle {
  private readonly perIp = new FixedWindowLimiter(PER_IP_FAILS, PER_IP_WINDOW_S * 1000)
  /** 全局桶的键固定，走同一套淘汰逻辑 */
  private readonly global = new FixedWindowLimiter(GLOBAL_FAILS, GLOBAL_WINDOW_S * 1000)

  /**
   * 入口占位。被拒直接 429 —— 固件把 429 映射成 PAIR_RESULT_RATE_LIMITED，
   * 锁 60 秒并保留已输入的码，用户不需要重敲。
   */
  begin(ip: string): void {
    const g = this.global.take('*')
    if (!g.allowed) {
      throw tooMany('CLAIM_RATE_LIMITED', '配对请求过于频繁，请稍后再试', g.retryAfterS)
    }
    const s = this.perIp.take(ip)
    if (!s.allowed) {
      this.global.refund('*')
      throw tooMany('CLAIM_RATE_LIMITED', `配对码错误次数过多，请 ${s.retryAfterS} 秒后再试`, s.retryAfterS)
    }
  }

  /**
   * 结算：`guilty` 为 true 表示这次确实是一次猜错，额度就此消耗；
   * 为 false（配对成功、或服务端自身故障）则把占位退掉。
   */
  settle(ip: string, guilty: boolean): void {
    if (guilty) return
    this.perIp.refund(ip)
    this.global.refund('*')
  }

  /** 测试与运维复位用 */
  reset(): void {
    this.perIp.reset()
    this.global.reset()
  }
}

export { isGuessFailure }

/** 统计口径：测试里要断言「成功不消耗额度」，需要能读到当前配置 */
export const CLAIM_LIMITS = {
  perIpWindowS: PER_IP_WINDOW_S,
  perIp: PER_IP_FAILS,
  globalWindowS: GLOBAL_WINDOW_S,
  global: GLOBAL_FAILS
}
