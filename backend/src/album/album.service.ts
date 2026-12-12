/**
 * album.service.ts — 云端唯一的规则化相册引擎（A03 / A05 云端侧 + A07 第 6 模板）
 *
 * 纪律：
 *   1. 每个模板都是**动态 SQL 查询**，不复制照片、不建本地队列；
 *   2. 每条 SQL 恒带 household_id=$1 AND deleted_at IS NULL AND upload_status='verified'，
 *      返回前按本户 assets 白名单二次校验（withHousehold 事务内的 q）；
 *   3. 时间字段严格二分：capture_time = captured_at（缺失 null），upload_time = created_at；
 *      years_ago / today_memory 绝不拿 created_at 冒充拍摄时间；
 *   4. travel_memory 只读 asset_index.search_text 的固定词表命中，不依赖 label_jobs /
 *      label_source / ai-service，不读坐标、不伪造地点；缺 captured_at 不参与时间条件；
 *   5. 设备侧只拿有序 asset_id（playlist）；URL 是逐 asset 单独换的短时效预签名 GET。
 */
import { Injectable, Logger } from '@nestjs/common'
import { Db, QueryFn } from '../common/db'
import { badRequest, notFound } from '../common/http'
import { StorageService } from '../common/storage'
import {
  GET_TTL_S,
  PLAYLIST_MAX,
  QUERY_DEFAULT_LIMIT,
  QUERY_MAX_LIMIT,
  RECENT_RECEIVED_SCAN,
  TEMPLATE_META,
  TRAVEL_TERMS
} from './album.config'
import {
  AlbumConfigInput,
  AlbumItemsInput,
  AlbumTemplateDescriptor,
  SmartAlbumItem,
  TEMPLATE_IDS,
  TemplateEnum,
  isTemplateId
} from './album.types'

/** 与 asset-semantics / body-guard 同口径的 uuid 校验 */
const UUID_RE = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i
/** 嵌在 SQL 正则字面量里的 uuid 形态（不含 / 分隔符） */
const UUID_SQL = '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'

interface RuleRow {
  id: string
  created_at: Date | string
  captured_at: Date | string | null
  favorite: boolean
  layers: Record<string, { key?: string }> | null
}

interface PrefRow {
  template_id: string
  enabled: boolean
  main_asset_id: string | null
}

interface Cursor {
  createdAt: string
  id: string
}

interface RulePage {
  rows: RuleRow[]
  /** 用于下一页游标的末行（不含手动置顶的主展示），避免重复/漏页 */
  end: RuleRow | null
  hasMore: boolean
}

@Injectable()
export class AlbumService {
  private readonly logger = new Logger('album')

  constructor(
    private readonly db: Db,
    private readonly storage: StorageService
  ) {}

  /** GET /v1/albums/templates：enabled 来自 album_prefs，缺省 enabled */
  async templates(householdId: string): Promise<{ items: AlbumTemplateDescriptor[] }> {
    return this.db.withHousehold(householdId, async (q) => {
      const prefs = await this.prefsOf(q, householdId)
      return {
        items: TEMPLATE_IDS.map((id) => ({
          template_id: id,
          name: TEMPLATE_META[id].name,
          enabled: prefs.get(id)?.enabled !== false,
          rule_hint: TEMPLATE_META[id].rule_hint
        }))
      }
    })
  }

  /**
   * GET /v1/albums/{template_id}/items
   * cursor 是 (created_at, asset_id) 复合游标，base64url 编码，不含户号/密钥。
   */
  async items(
    householdId: string,
    templateId: string,
    cursorRaw: string | null,
    limitRaw: number,
    input: AlbumItemsInput = {}
  ): Promise<{ items: SmartAlbumItem[]; next_cursor: string | null }> {
    const template = this.mustTemplate(templateId)
    const limit = normalizeLimit(limitRaw)
    const cursor = cursorRaw ? this.decodeCursor(cursorRaw) : null

    return this.db.withHousehold(householdId, async (q) => {
      const tz = await this.resolveTz(q, householdId, input.tz_offset_min)
      const page = await this.rowsFor(q, householdId, template, limit, cursor, tz)
      const next =
        page.hasMore && page.end
          ? this.encodeCursor(page.end.created_at, String(page.end.id))
          : null
      return { items: page.rows.map((row) => this.toItem(row)), next_cursor: next }
    })
  }

  /**
   * POST /v1/albums/{template_id}/config：关闭 / 替换当天主展示。
   * household_id 由 controller 从会话取，入参契约里根本没有这个字段。
   */
  async config(householdId: string, templateId: string, input: AlbumConfigInput) {
    const template = this.mustTemplate(templateId)
    if (typeof input.enabled !== 'boolean') {
      throw badRequest('INVALID_ARGUMENT', 'enabled 必须是 boolean')
    }
    const hasMain = Object.prototype.hasOwnProperty.call(input, 'main_asset_id')
    const wanted = hasMain ? input.main_asset_id ?? null : null
    if (wanted !== null && !UUID_RE.test(wanted)) {
      throw badRequest('INVALID_ARGUMENT', 'main_asset_id 必须是 uuid')
    }

    return this.db.withHousehold(householdId, async (q) => {
      const existing = await q<PrefRow>(
        'SELECT template_id, enabled, main_asset_id FROM album_prefs WHERE household_id = $1 AND template_id = $2',
        [householdId, template]
      )
      const current = existing[0] || null

      // 关闭即清空主展示；开启且不传 main_asset_id 则保留原值（替换需显式给新值）
      const mainAssetId = input.enabled
        ? hasMain
          ? wanted
          : current?.main_asset_id ?? null
        : null

      if (input.enabled && mainAssetId) {
        const owned = await q<{ id: string }>(
          `SELECT id FROM assets
            WHERE id = $1 AND household_id = $2 AND deleted_at IS NULL AND upload_status = 'verified'`,
          [mainAssetId, householdId]
        )
        if (!owned.length) throw notFound('ASSET_NOT_FOUND', '替换的主展示照片不存在')
      }

      await q(
        `INSERT INTO album_prefs (household_id, template_id, enabled, main_asset_id, updated_at)
         VALUES ($1, $2, $3, $4, now())
         ON CONFLICT (household_id, template_id) DO UPDATE SET
           enabled = EXCLUDED.enabled,
           main_asset_id = EXCLUDED.main_asset_id,
           updated_at = now()`,
        [householdId, template, input.enabled, mainAssetId]
      )

      this.logger.log(`album_config template=${template} enabled=${input.enabled}`)
      return { template_id: template, enabled: input.enabled, main_asset_id: mainAssetId }
    })
  }

  /** display_config 选模板：按 TEMPLATE_IDS 顺序取第一个仍启用的，全关则 null */
  async activeTemplate(householdId: string): Promise<TemplateEnum | null> {
    return this.db.withHousehold(householdId, async (q) => {
      const prefs = await this.prefsOf(q, householdId)
      return TEMPLATE_IDS.find((id) => prefs.get(id)?.enabled !== false) ?? null
    })
  }

  /**
   * display_config.playlist：展示配置快照，只有有序 asset_id，count ≤ 9。
   * 无 ack、不落盘、不写 pending_commands；与命令队列完全解耦。
   */
  async playlist(
    householdId: string,
    templateId: TemplateEnum = 'recent_upload',
    max: number = PLAYLIST_MAX
  ): Promise<string[]> {
    if (!isTemplateId(templateId)) return []
    const n = Math.max(1, Math.min(PLAYLIST_MAX, Math.floor(Number(max) || PLAYLIST_MAX)))
    return this.db.withHousehold(householdId, async (q) => {
      // 设备 playlist 不接 tz 参数，用该户最近一次上传的偏移（再缺回退 0）保持同一口径
      const tz = await this.resolveTz(q, householdId, null)
      const page = await this.rowsFor(q, householdId, templateId, n, null, tz)
      return page.rows.slice(0, n).map((row) => String(row.id))
    })
  }

  /* ------------------------- 规则 SQL ------------------------- */

  /**
   * 六条规则共用同一条骨架：$1 恒为本户，join / 过滤条件按模板拼装。
   * 占位符全部由服务端 add() 生成，模板 ID 经 isTemplateId 校验，无 SQL 注入面。
   */
  private ruleQuery(
    template: TemplateEnum,
    householdId: string,
    limit: number,
    cursor: Cursor | null,
    tz: number
  ): { sql: string; params: any[] } {
    const params: any[] = [householdId]
    const add = (value: any): string => {
      params.push(value)
      return `$${params.length}`
    }

    /*
     * P1-3 拍摄日单一口径（设计 §2.8）：
     *   左侧恒用**该资产自己的** captured_at_offset_min —— 还原"拍摄地那一天"；
     *   右侧只用 $tz 算"用户此刻所在时区里的今天/去年今天"。
     * 两侧绝不混用：东京用户看上海照片时，左=上海 9/1、右=东京今天 9/1 → 命中；
     * 若右侧也套到左侧，上海 9/1 23:30 会被翻成东京 9/2 而在 9/1 消失。
     * COALESCE(...,0) 让老数据（offset NULL）继续按 UTC 判日，与 V1.7 逐字节一致。
     * $tz 由 add() 占位，无拼接注入面。
     */
    // 只有按拍摄日过滤的模板才占 $tz，其它模板的占位符编号与 V1.7 完全一致
    const dayExpr = () => {
      const tzP = add(tz)
      return {
        asset:
          `((a.captured_at AT TIME ZONE 'UTC') + ` +
          `(COALESCE(a.captured_at_offset_min, 0) || ' minutes')::interval)`,
        now: `((now() AT TIME ZONE 'UTC') + (${tzP} || ' minutes')::interval)`
      }
    }

    let extra = ''
    switch (template) {
      case 'recent_upload':
        // 上传时间倒序；created_at 就是 upload_time，不用 captured_at
        break

      case 'today_memory': {
        // 拍摄地本地日 = 用户此刻本地日；缺 captured_at 时 ::date 得 NULL，自然不参与
        const d = dayExpr()
        extra = `AND (${d.asset})::date = (${d.now})::date`
        break
      }

      case 'years_ago': {
        // 同月同日、年份不同；MONTH/DAY/YEAR 三段共用同一对墙钟表达式，
        // 不混 session 时区，左侧恒用资产自己的偏移、右侧恒用 $tz。
        const d = dayExpr()
        extra =
          `AND a.captured_at IS NOT NULL` +
          ` AND EXTRACT(MONTH FROM ${d.asset}) = EXTRACT(MONTH FROM ${d.now})` +
          ` AND EXTRACT(DAY FROM ${d.asset}) = EXTRACT(DAY FROM ${d.now})` +
          ` AND EXTRACT(YEAR FROM ${d.asset}) <> EXTRACT(YEAR FROM ${d.now})`
        break
      }

      case 'favorite':
        extra = 'AND a.favorite = true'
        break

      case 'recent_received': {
        // 最近 N 条 show_assets 命令里出现的 asset_id；命令事件按 created_at 倒序
        const scan = add(RECENT_RECEIVED_SCAN)
        extra =
          `AND a.id IN (` +
          `  SELECT CASE WHEN x.aid ~ '${UUID_SQL}' THEN x.aid::uuid ELSE NULL END` +
          `    FROM (SELECT jsonb_array_elements_text(p.payload->'asset_ids') AS aid` +
          `            FROM pending_commands p` +
          `           WHERE p.household_id = $1 AND p.type = 'show_assets'` +
          `           ORDER BY p.created_at DESC` +
          `           LIMIT ${scan}) x` +
          `)`
        break
      }

      case 'travel_memory': {
        /*
         * A07：只认后台自动打标 / 既有手填写进 search_text 的固定场景词，
         * 不检查 label_jobs、不检查 label_source、不调 AI、不读坐标。
         * 时间上界 now() 避免「未来拍摄时间」混入；缺 captured_at 不参与时间条件
         * （PRD R14⑦），仍可凭词表命中。不设合成的下界数值（G07：不虚构阈值）。
         */
        const terms = add([...TRAVEL_TERMS])
        extra =
          `AND EXISTS (` +
          `  SELECT 1 FROM asset_index ai` +
          `   WHERE ai.household_id = $1 AND ai.asset_id = a.id` +
          `     AND EXISTS (SELECT 1 FROM unnest(${terms}::text[]) AS t(term)` +
          `                  WHERE ai.search_text ILIKE '%' || t.term || '%')` +
          `)` +
          `AND (a.captured_at IS NULL OR a.captured_at <= now())`
        break
      }
    }

    let cursorClause = ''
    if (cursor) {
      const at = add(cursor.createdAt)
      const id = add(cursor.id)
      cursorClause = ` AND (a.created_at, a.id) < (${at}::timestamptz, ${id}::uuid)`
    }
    const lim = add(limit)

    return {
      sql:
        `SELECT a.id, a.created_at, a.captured_at, a.favorite, a.layers` +
        `  FROM assets a` +
        ` WHERE a.household_id = $1 AND a.deleted_at IS NULL AND a.upload_status = 'verified'` +
        `   ${extra} ${cursorClause}` +
        ` ORDER BY a.created_at DESC, a.id DESC` +
        ` LIMIT ${lim}`,
      params
    }
  }

  /* ------------------------- 白名单与分页 ------------------------- */

  /**
   * 解析「用户此刻所在时区」：显式参数优先；缺失取本户**最近一次上传记录**的偏移，
   * 再缺失回退 0（UTC，设计明确定义的降级，不是猜）。仅用于规则等式右侧的 now()。
   */
  private async resolveTz(
    q: QueryFn,
    householdId: string,
    explicit: number | null | undefined
  ): Promise<number> {
    if (explicit !== undefined && explicit !== null) return explicit
    const rows = await q<{ captured_at_offset_min: number | null }>(
      `SELECT captured_at_offset_min FROM assets
        WHERE household_id = $1 AND deleted_at IS NULL
        ORDER BY created_at DESC, id DESC LIMIT 1`,
      [householdId]
    )
    return rows[0]?.captured_at_offset_min ?? 0
  }

  private async prefsOf(q: QueryFn, householdId: string): Promise<Map<TemplateEnum, PrefRow>> {
    const rows = await q<PrefRow>(
      'SELECT template_id, enabled, main_asset_id FROM album_prefs WHERE household_id = $1',
      [householdId]
    )
    const map = new Map<TemplateEnum, PrefRow>()
    for (const row of rows) {
      if (isTemplateId(row.template_id)) map.set(row.template_id, row)
    }
    return map
  }

  /** 白名单二次校验：同户、未删、verified 才算命中；顺序沿用规则查询结果 */
  private async verifyRows(
    q: QueryFn,
    householdId: string,
    rows: RuleRow[]
  ): Promise<Map<string, RuleRow>> {
    const ids = Array.from(new Set(rows.map((r) => String(r.id))))
    if (!ids.length) return new Map()
    const placeholders = ids.map((_, i) => `$${i + 2}`).join(',')
    const found = await q<RuleRow>(
      `SELECT id, created_at, captured_at, favorite, layers
         FROM assets
        WHERE household_id = $1 AND id IN (${placeholders})
          AND deleted_at IS NULL AND upload_status = 'verified'`,
      [householdId, ...ids]
    )
    return new Map(found.map((r) => [String(r.id), r]))
  }

  private async rowsFor(
    q: QueryFn,
    householdId: string,
    template: TemplateEnum,
    limit: number,
    cursor: Cursor | null,
    tz: number
  ): Promise<RulePage> {
    const prefs = await this.prefsOf(q, householdId)
    if (prefs.get(template)?.enabled === false) {
      return { rows: [], end: null, hasMore: false }
    }

    // 多取一行作 look-ahead：只有确实还有下一页才发 next_cursor
    const rule = this.ruleQuery(template, householdId, limit + 1, cursor, tz)
    const raw = await q<RuleRow>(rule.sql, rule.params)
    const page = raw.slice(0, limit)
    const allowed = await this.verifyRows(q, householdId, page)
    const verified = page
      .map((row) => allowed.get(String(row.id)))
      .filter((row): row is RuleRow => Boolean(row))

    let rows = verified
    if (template === 'today_memory' && cursor === null) {
      const mainId = prefs.get('today_memory')?.main_asset_id
      if (mainId && !rows.some((row) => String(row.id) === mainId)) {
        const replacement = await q<RuleRow>(
          `SELECT id, created_at, captured_at, favorite, layers
             FROM assets
            WHERE household_id = $1 AND id = $2 AND deleted_at IS NULL AND upload_status = 'verified'`,
          [householdId, mainId]
        )
        if (replacement.length) rows = [replacement[0], ...rows]
      }
    }

    return { rows, end: verified.length ? verified[verified.length - 1] : null, hasMore: raw.length > limit }
  }

  /* ------------------------- DTO / 游标 ------------------------- */

  /** 每一条单独换短时效凭证；业务响应不出现对象键、字节或长期凭证 */
  private toItem(row: RuleRow): SmartAlbumItem {
    const l2 = row.layers?.L2?.key
    const l1 = row.layers?.L1?.key
    return {
      asset_id: String(row.id),
      thumb_url: l2 ? this.storage.presignGet(l2, GET_TTL_S) : '',
      preview_url: l1 ? this.storage.presignGet(l1, GET_TTL_S) : '',
      capture_time: row.captured_at ? new Date(row.captured_at).toISOString() : null,
      upload_time: new Date(row.created_at).toISOString(),
      favorite: row.favorite === true
    }
  }

  private encodeCursor(createdAt: Date | string, id: string): string {
    return Buffer.from(`${new Date(createdAt).toISOString()}|${id}`, 'utf8').toString('base64url')
  }

  private decodeCursor(cursor: string): Cursor {
    if (typeof cursor !== 'string' || cursor.length === 0 || cursor.length > 512) {
      throw badRequest('INVALID_CURSOR', '游标格式不正确')
    }
    let raw = ''
    try {
      raw = Buffer.from(cursor, 'base64url').toString('utf8')
    } catch {
      throw badRequest('INVALID_CURSOR', '游标格式不正确')
    }
    const sep = raw.indexOf('|')
    if (sep <= 0) throw badRequest('INVALID_CURSOR', '游标格式不正确')
    const createdAt = raw.slice(0, sep)
    const id = raw.slice(sep + 1)
    const parsed = Date.parse(createdAt)
    if (!Number.isFinite(parsed) || !UUID_RE.test(id)) {
      throw badRequest('INVALID_CURSOR', '游标格式不正确')
    }
    return { createdAt: new Date(parsed).toISOString(), id }
  }

  private mustTemplate(value: string): TemplateEnum {
    if (!isTemplateId(value)) throw badRequest('INVALID_TEMPLATE', '未知的规则视图')
    return value
  }
}

/** limit 夹紧：缺省 20，上限 50（架构 §4.3 有界分页） */
export function normalizeLimit(value: number): number {
  const n = Number(value)
  if (!Number.isFinite(n) || n <= 0) return QUERY_DEFAULT_LIMIT
  return Math.min(Math.floor(n), QUERY_MAX_LIMIT)
}
