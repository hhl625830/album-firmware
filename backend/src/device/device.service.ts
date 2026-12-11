/**
 * device.service.ts — 设备生命周期：配对码、绑定、解绑、长期凭据换令牌
 *
 * 命令队列在 command 模块。这里只管「这台设备属于哪个家庭」，
 * 因为归属一旦错了，后面所有命令都会投给错误的人。
 *
 * 设备令牌只有 24h，而相框要常年在线，所以配平时额外下发一次性 device_secret
 * （设备存 NVS，永不过期），设备用它换 24h 访问令牌。服务端只存 sha256，
 * 且解绑即清空 —— 泄露一个数据库也换不出可用令牌。
 */
import { Injectable } from '@nestjs/common'
import { createHash, randomBytes, randomInt, randomUUID, timingSafeEqual } from 'node:crypto'
import { CommandService } from '../command/command.service'
import { Db } from '../common/db'
import { badRequest, conflict, notFound, unauthorized } from '../common/http'
import { signDevice } from '../common/tokens'
import { ClaimThrottle, isGuessFailure } from './claim-throttle'

const CLAIM_TTL_S = Number(process.env.CLAIM_CODE_TTL_S || 600)

/** 凭据前缀只用于人眼区分（日志里一眼看出是设备凭据而非令牌），不参与校验 */
const SECRET_PREFIX = 'dsec_'

/**
 * SN 字符集：与固件 `net_sn()` 的产出一致（字母数字），保留 `._:-` 以兼容早期样机。
 * 必须在服务端再校验一次 —— `reqString` 只查长度，不查字符集，而 SN 会进 SQL 与日志。
 */
const SN_RE = /^[A-Za-z0-9._:-]{4,64}$/
/** nonce：8 字节 hex，与固件 `esp_random()` 的编码一致 */
const NONCE_RE = /^[0-9a-f]{16}$/

function newSecret(): string {
  return SECRET_PREFIX + randomBytes(32).toString('base64url')
}

function hashSecret(secret: string): string {
  return createHash('sha256').update(secret, 'utf8').digest('hex')
}

/** 定长比较：先比长度再看内容，避免按字节短路泄露前缀 */
function secretMatches(secret: string, storedHex: string): boolean {
  const got = Buffer.from(hashSecret(secret), 'hex')
  const want = Buffer.from(storedHex, 'hex')
  return got.length === want.length && got.length > 0 && timingSafeEqual(got, want)
}

@Injectable()
export class DeviceService {
  private readonly throttle = new ClaimThrottle()

  constructor(private readonly db: Db, private readonly commands: CommandService) {}

  /**
   * 6 位配对码：家庭侧生成，设备侧输入。TTL 10min，一次性。
   *
   * 生成新码时把本户**未使用且未过期**的旧码一起作废：每多一个存活码，
   * 猜解面就多一份（n 个有效码 = 命中概率 n/1e6）。一个家庭同一时刻只该有
   * 一个码在等输入，用户重新生成就是「上一个不要了」。
   * 已 used_at 的码不动 —— 那是设备重放路径的凭据（同码同 SN 才放行）。
   */
  async createClaimCode(householdId: string) {
    await this.db.query(
      `UPDATE claim_codes SET expires_at = now() - interval '1 second'
        WHERE household_id = $1 AND used_at IS NULL AND expires_at > now()`,
      [householdId]
    )

    for (let attempt = 0; attempt < 5; attempt++) {
      const code = String(randomInt(0, 1_000_000)).padStart(6, '0')
      const row = await this.db.one<{ code: string; expires_at: Date }>(
        `INSERT INTO claim_codes (code, household_id, expires_at)
         VALUES ($1, $2, now() + ($3 || ' seconds')::interval)
         ON CONFLICT (code) DO NOTHING
         RETURNING code, expires_at`,
        [code, householdId, String(CLAIM_TTL_S)]
      )
      if (row) {
        return { code: row.code, expires_at: new Date(row.expires_at).toISOString(), expires_in: CLAIM_TTL_S }
      }
    }
    throw conflict('CLAIM_CODE_EXHAUSTED', '配对码生成失败，请重试')
  }

  /**
   * 设备凭码绑定（入口带猜解限流）。
   *
   * 这里先过闸门再进事务：被挡下的请求连「这条码存不存在」都问不到，
   * 否则限流只挡住写入、猜解者仍能靠 404/409 的差异把 1e6 空间筛一遍。
   * 结算口径见 ClaimThrottle：只有 404/409 算一次猜错，成功与服务端故障都退还额度。
   */
  async claim(body: { code: string; sn?: string | null; fw?: string | null; name?: string | null }, ip = '') {
    this.throttle.begin(ip)
    try {
      const out = await this.claimOnce(body)
      this.throttle.settle(ip, false)
      return out
    } catch (e) {
      this.throttle.settle(ip, isGuessFailure(e))
      throw e
    }
  }

  /**
   * 设备凭码绑定：同 SN 只复用同一台设备记录，不新建第二台。
   *
   * 但「复用」不等于「任意换户」：SN 不是秘密（MAC 派生、BLE 广播里带尾号），
   * 只凭自己家的配对码 + 猜到的 SN 就能改 household_id，等于远程夺机。
   * 跨户必须先由原户或设备自己解绑（unbound_at 非空），换户转让走这条路径。
   *
   * `device_secret` 只在这一次响应里出现，服务端从此只有它的 sha256。
   * 设备必须立刻写 NVS —— 丢了就只能重新配对（这是刻意的：凭据可重取等于没凭据）。
   *
   * **同 SN 重放**：响应丢失后设备会用同一个码再试一次。此时码已被消费，
   * 但「同码 + 同 SN」证明是同一台设备，重新下发新凭据并置 `replayed: true`；
   * 旧 secret 反正没送达，直接作废。不同 SN 一律 `CLAIM_CODE_USED`。
   */
  private async claimOnce(body: { code: string; sn?: string | null; fw?: string | null; name?: string | null }) {
    const secret = newSecret()
    const secretHash = hashSecret(secret)
    let replayed = false
    /** 这台设备是否**从别的家庭转过来**（决定要不要补一条 purge_all） */
    let rebound = false

    const out = await this.db.tx(async (q) => {
      const row = (
        await q<{ household_id: string; expires_at: Date; used_at: Date | null; claimed_sn: string | null }>(
          'SELECT household_id, expires_at, used_at, claimed_sn FROM claim_codes WHERE code = $1 FOR UPDATE',
          [body.code]
        )
      )[0]
      if (!row) throw notFound('CLAIM_CODE_NOT_FOUND', '配对码不存在')

      /*
       * 重放判定必须在「已用」之前：设备可能已经发出 claim 但响应在路上丢了。
       * 判据是「同一个码 + 同一个 SN」，只有设备能证明"这台就是我"，别的设备拿
       * 一个被用过的码进来一律 409。没有 SN 的 claim 无法区分重放与冒用，不给重放。
       */
      const replay = row.used_at !== null && !!body.sn && row.claimed_sn === body.sn
      if (row.used_at !== null && !replay) throw conflict('CLAIM_CODE_USED', '配对码已被使用')
      replayed = replay

      if (row.used_at === null) {
        if (new Date(row.expires_at).getTime() < Date.now()) {
          throw conflict('CLAIM_CODE_EXPIRED', '配对码已过期，请重新生成')
        }
        await q('UPDATE claim_codes SET used_at = now(), claimed_sn = $2 WHERE code = $1', [
          body.code,
          body.sn ?? null
        ])
      }

      /* FOR UPDATE 锁住设备行：两户同时拿自家码绑同一 SN 时，后者等到前者提交后
         能看到新的 household_id，不会双双通过检查。 */
      const existing = body.sn
        ? (
            await q<{ id: string; household_id: string; unbound_at: Date | null }>(
              'SELECT id, household_id, unbound_at FROM devices WHERE sn = $1 FOR UPDATE',
              [body.sn]
            )
          )[0]
        : undefined

      /* 声称重放但库里没有这台 SN：数据不一致，按「已被使用」打发，别假装成功 */
      if (replay && !existing) throw conflict('CLAIM_CODE_USED', '配对码已被使用，请重新生成')

      /* 跨户夺机闸门：SN 可枚举，配对码只证明「调用方是哪个家庭」，
         不证明「这台设备属于我」。已绑在别户且未解绑的设备一律拒绝。 */
      if (existing && existing.household_id !== row.household_id && !existing.unbound_at) {
        throw conflict(
          'DEVICE_BOUND_TO_OTHER_HOUSEHOLD',
          '该设备已绑定其他家庭，请先在原家庭解绑后再配对'
        )
      }

      let deviceId: string
      if (existing) {
        deviceId = existing.id
        /*
         * 只有"从别的家庭转过来"才需要 purge_all：
         * 换户后设备本地缓存里可能还留着旧户照片的缩略图，而 `photo_restore_last()`
         * 会在断网/重启时把它捞出来上屏 —— 那就是串户。
         * 全新绑定没有任何旧缓存可清，也就不写这条命令（少一条命令 = 少一次设备空转，
         * 也让首个 show_assets 的 generation 仍是 1）。
         */
        rebound = existing.household_id !== row.household_id
        await q(
          `UPDATE devices
              SET household_id = $2, fw = $3, name = COALESCE($4, name),
                  bound_at = now(), unbound_at = NULL,
                  cmd_generation = 0, acked_generation = 0,
                  secret_hash = $5
            WHERE id = $1`,
          [deviceId, row.household_id, body.fw, body.name, secretHash]
        )
      } else {
        deviceId = randomUUID()
        await q(
          `INSERT INTO devices (id, household_id, sn, name, fw, secret_hash)
           VALUES ($1, $2, $3, $4, $5, $6)`,
          [deviceId, row.household_id, body.sn, body.name || '相框', body.fw, secretHash]
        )
      }

      return {
        device_id: deviceId,
        household_id: row.household_id,
        ...signDevice(deviceId, row.household_id)
      }
    })

    /*
     * 转赠后的 purge_all 放在事务**之后**补发：它是「双保险」，不是绑定成立的必要条件。
     * 补发失败绝不能让一次已经成功的绑定变成 500 —— 设备此刻已经拿到新令牌了，
     * 回滚会把"我已换户"变成"两户都对不上"。
     */
    if (rebound) {
      await this.commands.enqueuePurgeAll(out.household_id, out.device_id).catch(() => '')
    }

    return { ...out, device_secret: secret, replayed }
  }

  /**
   * 扫码即绑定：手机把设备登记到当前家庭，**不要求设备已经联网**。
   *
   * 与 claim() 的分工，一句话：claim 是设备自己换凭据，bindByQr 是手机替设备登记归属。
   *   - claim()：设备发起，要先有网，且用 6 位码证明「我就在现场」；
   *   - bindByQr()：手机发起，归属直接来自已登录会话，设备可以还停在二维码页。
   *
   * 为什么可以不要 6 位码：在场证明从「屏幕上的 6 位数字」换成「BLE 读到的 nonce」。
   * nonce 只有物理靠近（BLE 十米内）才读得到，且 64 bit 不可枚举（6 位码只有 1e6）。
   * 这条通道成立的前提是**小程序不提供手输 sn/nonce 的入口** —— 一旦提供，nonce
   * 就退化成公开字符串，安全性与「知道 SN 就能绑」相同。
   *
   * 闸门与 claim() 一字不差：SN 已绑在别户且未解绑一律 409，杜绝「知道 SN 就夺机」。
   * 同户重复调用按幂等处理并重新下发 secret —— 设备没收到凭据时会原样重试。
   */
  async bindByQr(
    body: { sn: string; nonce?: string | null; fw?: string | null; name?: string | null },
    householdId: string
  ) {
    const sn = body.sn
    if (!SN_RE.test(sn)) throw badRequest('INVALID_SN', '设备编号格式不正确')
    /* nonce 只校验形状、不参与验证：服务端从未见过设备生成的 nonce，无从比对。
     * 它的作用是强制小程序先连上 BLE 才能拿到值，并在日志里留下一次在场痕迹。 */
    if (body.nonce != null && body.nonce !== '' && !NONCE_RE.test(body.nonce)) {
      throw badRequest('INVALID_NONCE', '绑定凭证格式不正确')
    }

    const secret = newSecret()
    const secretHash = hashSecret(secret)
    /** 与 claim 同一口径：只有从别的家庭转过来才补 purge_all */
    let rebound = false

    const deviceId = await this.db.tx(async (q) => {
      /* FOR UPDATE 锁住设备行：两户同时扫同一台时，后者等到前者提交后能看到新的
         household_id，不会双双通过检查。 */
      const existing = (
        await q<{ id: string; household_id: string; unbound_at: Date | null }>(
          'SELECT id, household_id, unbound_at FROM devices WHERE sn = $1 FOR UPDATE',
          [sn]
        )
      )[0]

      if (existing && existing.household_id !== householdId && !existing.unbound_at) {
        throw conflict(
          'DEVICE_BOUND_TO_OTHER_HOUSEHOLD',
          '该设备已绑定其他家庭，请先在原家庭解绑后再配对'
        )
      }

      if (existing) {
        rebound = existing.household_id !== householdId
        await q(
          `UPDATE devices
              SET household_id = $2, fw = COALESCE($3, fw), name = COALESCE($4, name),
                  bound_at = now(), unbound_at = NULL,
                  cmd_generation = 0, acked_generation = 0,
                  secret_hash = $5
            WHERE id = $1`,
          [existing.id, householdId, body.fw, body.name, secretHash]
        )
        return existing.id
      }

      const id = randomUUID()
      await q(
        `INSERT INTO devices (id, household_id, sn, name, fw, secret_hash)
         VALUES ($1, $2, $3, $4, $5, $6)`,
        [id, householdId, sn, body.name || '相框', body.fw, secretHash]
      )
      return id
    })

    if (rebound) {
      await this.commands.enqueuePurgeAll(householdId, deviceId).catch(() => '')
    }

    return {
      device_id: deviceId,
      household_id: householdId,
      device_secret: secret,
      ...signDevice(deviceId, householdId)
    }
  }

  /**
   * 用长期凭据换 24h 访问令牌。
   *
   * 注意：claim 不写 last_seen_at，只有 pending 与 token 轮换写 —— 一个字段一个写者，
   * 「在线」严格等于「设备最近主动证明过自己活着」，配对动作本身不算。
   *设备每 12h 换一次（留一半余量），
   * 换失败才允许继续用旧令牌直到过期 —— 不能因为一次网络抖动就停止上报。
   */
  async rotateToken(body: { device_id: string; secret: string }) {
    const row = await this.db.one<{
      id: string
      household_id: string
      secret_hash: string | null
      unbound_at: Date | null
    }>('SELECT id, household_id, secret_hash, unbound_at FROM devices WHERE id = $1', [body.device_id])

    if (!row) throw notFound('DEVICE_NOT_FOUND', '设备不存在')
    if (row.unbound_at) throw unauthorized('DEVICE_UNBOUND', '设备已解绑，请重新配对')
    if (!row.secret_hash) {
      throw unauthorized('DEVICE_SECRET_MISSING', '该设备尚未下发长期凭据，请重新配对')
    }
    if (!secretMatches(body.secret, row.secret_hash)) {
      throw unauthorized('DEVICE_SECRET_INVALID', '设备凭据不正确')
    }

    await this.db.query('UPDATE devices SET last_seen_at = now() WHERE id = $1', [row.id])

    return {
      device_id: row.id,
      household_id: row.household_id,
      ...signDevice(row.id, row.household_id)
    }
  }

  /**
   * 解除绑定：清掉长期凭据（换不出令牌），设备侧下次拉命令会拿到 404。
   *
   * **解绑与「作废本机未执行命令」必须原子完成**（V1.7 T25）：
   * 只解绑不作废，队列里那条还没被拉走的命令会在设备换户后被新户设备捞走
   * （`pending()` 已补 household_id 过滤作为第二道闸，但那张旧行也不该留在队列里）；
   * 只作废不解绑，设备会继续轮询到已作废之外的命令。
   * 记 `expires_at = now()` 而不是 ack —— 设备根本没执行，不能伪造回执。
   */
  async unbind(householdId: string, deviceId: string) {
    return this.db.tx(async (q) => {
      const rows = await q<{ id: string }>(
        `UPDATE devices SET unbound_at = now(), secret_hash = NULL
          WHERE id = $1 AND household_id = $2 AND unbound_at IS NULL RETURNING id`,
        [deviceId, householdId]
      )
      if (!rows.length) throw notFound('DEVICE_NOT_FOUND', '设备不存在或已解绑')
      await this.commands.voidPendingForHouseholdInTx(q, householdId, deviceId)
      return { device_id: deviceId, unbound: true as const }
    })
  }

  /**
   * 给相框改名（小程序侧）。
   *
   * 为什么这条不是「锦上添花」：`devices.name` 唯一的写入点是 claim，而名字来自
   * **设备**上报的 body —— 固件从来没传过 name，于是每台相框都叫默认值「相框」。
   * 一户只有一台时无所谓；一旦有两台，小程序的多台选择器里就是两行
   * 「相框（在线）」「相框（在线）」，用户根本没法定点选哪一台。
   *
   * 归属由会话派生（householdId 来自令牌，不从 body 取），`unbound_at IS NULL`
   * 保证改不到已解绑的设备。改名不影响 `bound_at`，家庭内排序不变。
   */
  async rename(householdId: string, deviceId: string, name: string) {
    const row = await this.db.one(
      `UPDATE devices SET name = $3
        WHERE id = $1 AND household_id = $2 AND unbound_at IS NULL
        RETURNING id, name`,
      [deviceId, householdId, name]
    )
    if (!row) throw notFound('DEVICE_NOT_FOUND', '设备不存在或已解绑')
    return { device_id: row.id, name: row.name }
  }

  /**
   * 设备自我解绑（长按屏幕 → 确认后由相框发起）。
   *
   * 不需要 householdId：调用方已经用设备令牌证明了「我是这台设备」，
   * 拿到的 deviceId 来自令牌 claim，不是请求体 —— 所以不存在「解绑别人」的可能。
   * 幂等（COALESCE 保留首次解绑时间）：弱网重试、重复触发都不会报错，
   * 而设备侧的解绑流程不接受「服务端说失败」这个结果 —— 它清完本地凭据就重启了。
   */
  async selfUnbind(deviceId: string) {
    /* 与 unbind 同一套动作：先读 household_id（作废命令要用），再解绑 + 作废，同一事务 */
    const row = await this.db.one<{ household_id: string }>(
      'SELECT household_id FROM devices WHERE id = $1',
      [deviceId]
    )
    if (!row) throw notFound('DEVICE_NOT_FOUND', '设备不存在')
    await this.db.tx(async (q) => {
      await q(
        `UPDATE devices SET unbound_at = COALESCE(unbound_at, now()), secret_hash = NULL
          WHERE id = $1`,
        [deviceId]
      )
      await this.commands.voidPendingForHouseholdInTx(q, row.household_id, deviceId)
    })
    return { device_id: deviceId, unbound: true }
  }
}
