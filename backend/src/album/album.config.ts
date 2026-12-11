/**
 * album.config.ts — 规则相册的冻结常量（纯数据，无 IO）
 *
 * 来源纪律：本文件只放架构 / PRD 已拍板的口径，不编造数值。
 *   - 6 个模板名称与规则提示：架构 §4.3 / §〇 拍板 7；
 *   - 旅行主题词表：架构 §4.3「与 vocab.ts 同形态的常量」+ PRD R14；
 *   - 分页 / 播放列表上限：架构 §4.4 `playlist` count ≤ 9，列表 limit 取有界扫描值；
 *   - 预签名 GET 有效期：common/storage.ts「短时效（≤15min）」。
 * 这里不引 search/、ai-service/ 的任何运行时逻辑，避免 G06 重复建设。
 */
import type { TemplateEnum } from './album.types'

/** 模板展示名称与规则提示；顺序即 TEMPLATE_IDS 顺序，不另建配置入口（用户零配置） */
export const TEMPLATE_META: Readonly<Record<TemplateEnum, { name: string; rule_hint: string }>> =
  Object.freeze({
    recent_upload: {
      name: '最近上传',
      rule_hint: '按上传时间倒序，系统自动生成'
    },
    today_memory: {
      name: '今日记忆',
      rule_hint: '只取拍摄时间为今天的照片，可手动替换当天主展示'
    },
    years_ago: {
      name: '往年今日',
      rule_hint: '只取拍摄时间同月同日、年份不同的照片'
    },
    favorite: {
      name: '收藏照片',
      rule_hint: '只取已收藏的照片，按上传时间倒序'
    },
    recent_received: {
      name: '最近收到',
      rule_hint: '按最近投送命令关联的照片倒序'
    },
    travel_memory: {
      name: '旅行记忆',
      rule_hint: '只取后台自动写入的场景词命中旅行主题的照片，不读取坐标'
    }
  })

/**
 * 旅行主题词表。架构 §4.3 明确要求「与 vocab.ts 同形态的常量」，
 * 但词表本身属于 A03 规则，不进 search/vocab.ts（该文件冻结）。
 * 只读 asset_index.search_text，不检查 label_jobs / label_source / ai-service。
 */
export const TRAVEL_TERMS: readonly string[] = Object.freeze([
  '旅行',
  '出游',
  '自驾',
  '海边',
  '雪山',
  '古镇'
])

/** GET /v1/albums/.../items 默认每页条数（有界扫描，非实测指标） */
export const QUERY_DEFAULT_LIMIT = 20
/** 单页硬上限，防止一次把十万张级库扫进内存 */
export const QUERY_MAX_LIMIT = 50
/** 架构 §4.4：display_config.playlist count ≤ 9 */
export const PLAYLIST_MAX = 9
/** 最近收到只回看最近 N 条命令，避免扫全表；与单页上限同量级的有界扫描 */
export const RECENT_RECEIVED_SCAN = 50

/**
 * 拍摄偏移（`assets.captured_at_offset_min`）的合法区间：UTC±14h，单位分钟。
 * 与迁移 `202612121100_asset_capture_offset.sql` 的 CHECK（-840..840）同源，
 * 改一处必须改另一处 —— 客户端/接口校验与数据库约束不能给出两个区间。
 */
export const TZ_OFFSET_MIN = -840
export const TZ_OFFSET_MAX = 840

/** 预签名 GET 有效期：storage.ts 契约 ≤15min，环境配置再大也夹紧 */
function presignTtlS(): number {
  const raw = Number(process.env.GET_TTL_S || 900)
  return Number.isFinite(raw) && raw > 0 ? Math.min(Math.floor(raw), 900) : 900
}
export const GET_TTL_S = presignTtlS()

/** 免打扰缺省值：架构 §4.4 display_config 示例（22:00 → 07:00），非实测阈值 */
export const DEFAULT_QUIET_HOURS: Readonly<{ start: string; end: string }> = Object.freeze({
  start: '22:00',
  end: '07:00'
})

/** 轮播间隔：架构 §8.2 要求 T04 真机标定后写回，云端先给骨架默认值 0 */
export const SLIDESHOW_INTERVAL_MS = 0

/**
 * 云端下发值的合法区间，与固件 `DISPLAY_INTERVAL_MIN_MS / MAX` 同一口径
 * （firmware/components/app_core/include/display_config.h）。两边不一致时，
 * 设备会静默夹紧到另一个值 —— 标定记录就对不上了。
 */
export const SLIDESHOW_MIN_MS = 1000
export const SLIDESHOW_MAX_MS = 600000
