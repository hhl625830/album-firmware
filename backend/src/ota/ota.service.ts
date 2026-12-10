/**
 * ota.service.ts — 固件发布与清单下发
 *
 * 设备每天来问一次「有没有比我新的」。这个接口最容易出的不是网络问题，
 * 而是**下发了一份装不上或装错了的包**，所以校验全部压在发布侧：
 *
 *   1. 对象实况（字节数 + sha256）必须与清单声明一致才允许发布。
 *      设备侧要到「写完 1MB、算完摘要」才发现不对，那时已经白费一次满速传输，
 *      而且日志在用户家里，没人看得到。
 *   2. 同一 version_code 只允许一条未撤回的记录。两个 sha 不同、版本号相同的包
 *      同时在线，出问题时无法对齐「这台机器装的到底是哪一份」。
 *   3. 下发只认 `version_code` 严格大于。允许相等就等于允许重放一份旧清单
 *      把设备降级回有漏洞的版本 —— 设备侧没有别的字段能识别出这件事。
 *
 * 灰度分桶按 `sha256(release_id + ':' + device_id)` 取模。**混合 release_id 是有意的**：
 * 只按 device_id 哈希的话，那台机器永远在桶内或永远在桶外，5% → 50% 时扩样本
 * 扩不进来，长期只有同一小批用户先踩坑。加上 release_id，每个版本换一批先升的机器。
 */
import { Injectable, Logger } from '@nestjs/common'
import { createHash, randomUUID } from 'node:crypto'
import { Db } from '../common/db'
import { badRequest, conflict, notFound } from '../common/http'
import { StorageService } from '../common/storage'

/** 单槽 5MB，与固件侧 OTA_SLOT_MAX 一致；超过就没法装，早拒比晚拒好 */
const MAX_IMAGE_BYTES = 5 * 1024 * 1024

/** 下载链接时效：固件一轮下载兜底 15min，给两倍余量。中途过期会白下 */
const DOWNLOAD_TTL_S = 1800

/** 一次查多少条候选：最新版可能没把这台设备排进灰度，上一版也许能发 */
const CANDIDATE_LIMIT = 20

export interface ReleaseRow {
  id: string
  version_code: number
  version: string
  object_key: string
  size: string | number
  sha256: string
  notes: string | null
  rollout_pct: number
  published_at: Date | null
  yanked_at: Date | null
  created_at: Date
}

export interface Manifest {
  version_code: number
  version: string
  size: number
  sha256: string
  url: string
  expires_in: number
}

/**
 * 灰度命中判定。pct>=100 全放、<=0 全不放，中间按桶号取模。
 * 桶号用前 4 字节而不是取模整个哈希：`% 100` 的偏置在 2^32 下约 1e-8，无所谓。
 */
function inRollout(releaseId: string, deviceId: string, pct: number): boolean {
  if (pct >= 100) return true
  if (pct <= 0) return false
  const h = createHash('sha256').update(releaseId + ':' + deviceId).digest()
  return h.readUInt32BE(0) % 100 < pct
}

@Injectable()
export class OtaService {
  private readonly logger = new Logger('ota')

  constructor(
    private readonly db: Db,
    private readonly storage: StorageService
  ) {}

  /**
   * 设备侧：挑一份它能装的镜像。没有就给 null（控制器回 204）。
   *
   * `curCode <= 0` 直接不发：固件侧在版本串认不出来时就是这个值，它自己也不会来问；
   * 真来了也不能发 —— 装完还是识别不出来，会变成每次开机都重装一遍的死循环。
   */
  async resolve(deviceId: string, curCode: number, curVersion: string | null): Promise<Manifest | null> {
    // 顺带把设备当前版本回写：只在真的变了才写，日检一次 × 全量设备，
    // 无条件 UPDATE 会在每台设备上每天产生一行新版本，纯属写放大。
    if (curVersion) {
      try {
        await this.db.query(
          `UPDATE devices SET fw = $2 WHERE id = $1 AND fw IS DISTINCT FROM $2`,
          [deviceId, curVersion.slice(0, 32)]
        )
      } catch (e) {
        // 展示字段写失败不该挡住升级本身
        this.logger.warn(`回写设备版本失败 device=${deviceId}: ${(e as Error).message}`)
      }
    }

    if (!Number.isInteger(curCode) || curCode <= 0) return null

    const rows = await this.db.query<ReleaseRow>(
      `SELECT id, version_code, version, object_key, size, sha256, rollout_pct
         FROM firmware_releases
        WHERE published_at IS NOT NULL
          AND yanked_at IS NULL
          AND version_code > $1
        ORDER BY version_code DESC
        LIMIT $2`,
      [curCode, CANDIDATE_LIMIT]
    )

    for (const r of rows) {
      if (!inRollout(r.id, deviceId, r.rollout_pct)) continue
      return {
        version_code: r.version_code,
        version: r.version,
        size: Number(r.size),
        sha256: r.sha256,
        url: this.storage.presignGet(r.object_key, DOWNLOAD_TTL_S),
        expires_in: DOWNLOAD_TTL_S
      }
    }
    return null
  }

  /* ------------------------------------------------------------ 发布侧 */

  /**
   * 建草稿并给上传票。对象键带内容前缀，同码重传不会覆盖上一次的对象。
   * 入参故意是 Record 而非具体接口：四个字段都要逐项校验类型，
   * 声明成强类型只会在运行时被绕过（body 是 any），反而给人「已经校验过」的错觉。
   */
  async createRelease(input: Record<string, unknown>) {
    const code = requireInt(input.version_code, 'version_code', 1, 99_999_999)
    const version = requireStr(input.version, 'version', 32)
    // 固件从 version 串算出 cur_version_code；发布侧的 code 必须同一体系，
    // 否则设备永远判「不是更新版」。口径见 versionCodeOf() 注释。
    const derived = versionCodeOf(version)
    if (derived === null || derived !== code) {
      throw badRequest(
        'VERSION_CODE_MISMATCH',
        `version_code 必须等于 version 串解析值（${version} → ${derived ?? '无法解析'}）`
      )
    }
    const size = requireInt(input.size, 'size', 1, MAX_IMAGE_BYTES)
    const sha = requireSha(input.sha256)
    const notes = input.notes === undefined || input.notes === null ? null : String(input.notes).slice(0, 500)
    const pct = input.rollout_pct === undefined ? 100 : requireInt(input.rollout_pct, 'rollout_pct', 0, 100)

    const live = await this.db.one<{ id: string }>(
      `SELECT id FROM firmware_releases WHERE version_code = $1 AND yanked_at IS NULL`,
      [code]
    )
    if (live) {
      // 同一版本号已有未撤回的记录：要么撤回旧的，要么升版本号。静默覆盖会让
      // 已经装了旧包的那批设备永远拿不到"新包"，而两边的版本号还是一样的。
      throw conflict('RELEASE_EXISTS', `version_code=${code} 已有未撤回的发布，请先撤回再发布`)
    }

    const id = randomUUID()
    const key = `fw/${code}/${sha.slice(0, 12)}.bin`
    await this.db.query(
      `INSERT INTO firmware_releases (id, version_code, version, object_key, size, sha256, notes, rollout_pct)
       VALUES ($1, $2, $3, $4, $5, $6, $7, $8)`,
      [id, code, version, key, size, sha, notes, pct]
    )

    return {
      release_id: id,
      version_code: code,
      upload: {
        url: this.storage.presignPut(key, 'application/octet-stream'),
        method: 'PUT',
        headers: { 'content-type': 'application/octet-stream' },
        expires_in: 900
      }
    }
  }

  /**
   * 发布：把「清单里写的」与「对象里实际有的」对一遍。
   *
   * 这一步不能省。设备侧的摘要校验只能保证「下载没坏」，保证不了
   * 「清单描述的包和 CDN 上那个包是同一个」—— 上传被截断、被覆盖、
   * 传错文件，在这里全是几百毫秒的事，在设备侧全是明天再试一次。
   */
  async publish(id: string, rolloutPct?: unknown) {
    const row = await this.db.one<ReleaseRow>(
      `SELECT id, version_code, size, sha256, object_key, published_at, yanked_at
         FROM firmware_releases WHERE id = $1`,
      [id]
    )
    if (!row) throw notFound('RELEASE_NOT_FOUND', '发布记录不存在')
    if (row.yanked_at) throw conflict('RELEASE_YANKED', '该版本已撤回，不能重新发布')

    const actual = await this.storage.digest(row.object_key)
    if (!actual.exists) throw badRequest('OBJECT_MISSING', '镜像还没上传到对象存储')
    if (actual.bytes !== Number(row.size)) {
      throw badRequest(
        'SIZE_MISMATCH',
        `对象实际 ${actual.bytes} 字节，清单声明 ${Number(row.size)} 字节`
      )
    }
    if (actual.sha256 !== row.sha256) {
      throw badRequest('DIGEST_MISMATCH', '对象 sha256 与清单声明不一致，拒绝发布')
    }

    const pct =
      rolloutPct === undefined || rolloutPct === null
        ? null
        : requireInt(rolloutPct, 'rollout_pct', 0, 100)

    const out = await this.db.one<ReleaseRow>(
      `UPDATE firmware_releases
          SET published_at = COALESCE(published_at, now()),
              rollout_pct = COALESCE($2, rollout_pct)
        WHERE id = $1
        RETURNING id, version_code, version, size, sha256, rollout_pct, published_at`,
      [id, pct]
    )
    return this.toDto(out!)
  }

  /**
   * 撤回：立刻不再下发，但记录保留。
   * 删记录的话，「这批设备装的哪个包」就查不到了 —— 而发现问题的时刻，
   * 正是最需要回答这个问题的时候。
   */
  async yank(id: string) {
    const out = await this.db.one<ReleaseRow>(
      `UPDATE firmware_releases SET yanked_at = now()
        WHERE id = $1 AND yanked_at IS NULL
        RETURNING id, version_code, version, size, sha256, rollout_pct, published_at, yanked_at`,
      [id]
    )
    if (!out) throw notFound('RELEASE_NOT_FOUND', '发布记录不存在或已撤回')
    return this.toDto(out)
  }

  async list() {
    const rows = await this.db.query<ReleaseRow>(
      `SELECT id, version_code, version, size, sha256, notes, rollout_pct,
              published_at, yanked_at, created_at
         FROM firmware_releases ORDER BY version_code DESC LIMIT 50`
    )
    return { releases: rows.map((r) => this.toDto(r)) }
  }

  private toDto(r: ReleaseRow) {
    return {
      release_id: r.id,
      version_code: r.version_code,
      version: r.version,
      size: Number(r.size),
      sha256: r.sha256,
      rollout_pct: r.rollout_pct,
      notes: r.notes ?? null,
      published_at: r.published_at ? new Date(r.published_at).toISOString() : null,
      yanked_at: r.yanked_at ? new Date(r.yanked_at).toISOString() : null
    }
  }
}

/* ------------------------------------------------------------ 入参校验 */

function requireInt(v: unknown, key: string, min: number, max: number): number {
  if (typeof v !== 'number' || !Number.isInteger(v) || v < min || v > max) {
    throw badRequest('INVALID_ARGUMENT', `${key} 必须是 ${min}..${max} 的整数`)
  }
  return v
}

function requireStr(v: unknown, key: string, maxLen: number): string {
  if (typeof v !== 'string' || v.length === 0 || v.length > maxLen) {
    throw badRequest('INVALID_ARGUMENT', `${key} 必须是 1..${maxLen} 字符的字符串`)
  }
  return v
}

/**
 * version 串 → version_code，规则必须与固件 ota_version_code_from_str() 逐字一致：
 *   v?MAJOR[.MINOR[.PATCH]][-后缀] → MAJOR*10000 + MINOR*100 + PATCH
 * 设备的 cur_version_code 就是这么从 app_desc.version 算出来的（见 sdkconfig.defaults
 * 的 CONFIG_APP_PROJECT_VER 与 firmware/components/app_ota/ota_manifest.c）。
 * 若发布侧另填一套编号（例如按序号 42/43/44），固件算出的 10402 会永远比它大，
 * manifest 的 `version_code > $1` 一条都查不出来 —— OTA 通道开着却永远升不了级。
 * 解析不出来返回 null，由调用方判 400，不静默放行。
 */
export function versionCodeOf(version: string): number | null {
  const m = /^\s*[vV]?(\d{1,2})(?:\.(\d{1,2})(?:\.(\d{1,2}))?)?/.exec(version)
  if (!m) return null
  return Number(m[1]) * 10000 + Number(m[2] ?? 0) * 100 + Number(m[3] ?? 0)
}

/** 摘要一律归一小写：服务端算出来的 hex 是小写，声明写大写就永远对不上 */
function requireSha(v: unknown): string {
  if (typeof v !== 'string' || !/^[0-9a-fA-F]{64}$/.test(v)) {
    throw badRequest('INVALID_ARGUMENT', 'sha256 必须是 64 位十六进制')
  }
  return v.toLowerCase()
}
