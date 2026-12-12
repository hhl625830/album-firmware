/**
 * album.types.ts — A03/A05 智能相册契约（契约先行，规则实现属 T03）
 *
 * 这一层只定义形状：模板 ID 的唯一真相、列表项 DTO、配置入参。
 * sql 规则、cursor 编解码、模板启用判断都在 T03 的 AlbumService 里，不在这里塞逻辑。
 * 时间字段严格二分：capture_time 来自 assets.captured_at（缺失为 null），
 * upload_time 来自 assets.created_at；任何情况下都不许互相兜底。
 */

/** 六个固定模板；与 infra/migrations/202611270200_album_device_prefs.sql 的 template_id 同一口径 */
export type TemplateEnum =
  | 'recent_upload'
  | 'today_memory'
  | 'years_ago'
  | 'favorite'
  | 'recent_received'
  | 'travel_memory'

/** 模板 ID 唯一真相：接口枚举校验、seed 配置、 AlbumService 都从这里取 */
export const TEMPLATE_IDS: readonly TemplateEnum[] = Object.freeze([
  'recent_upload',
  'today_memory',
  'years_ago',
  'favorite',
  'recent_received',
  'travel_memory'
])

export function isTemplateId(value: unknown): value is TemplateEnum {
  return typeof value === 'string' && (TEMPLATE_IDS as readonly string[]).includes(value)
}

/** GET /v1/albums/templates 的单项 */
export interface AlbumTemplateDescriptor {
  template_id: TemplateEnum
  name: string
  enabled: boolean
  rule_hint: string
}

/** POST /v1/albums/{template_id}/config 入参：household_id 由会话派生，契约中不出现 */
export interface AlbumConfigInput {
  enabled: boolean
  main_asset_id?: string | null
}

/**
 * GET /v1/albums/{template_id}/items 的可选时区入参（P1-3）。
 *
 * 只用于「等式右侧的 now()」算用户此刻的本地日；每条资产自身仍用自己的
 * `captured_at_offset_min` 还原拍摄地本地日，两者绝不混用（设计 §2.8）。
 * 缺失时由服务端回退该户最近一次上传的 offset，再缺回退 0（UTC）。
 */
export interface AlbumItemsInput {
  tz_offset_min?: number | null
}

/**
 * GET /v1/albums/{template_id}/items 的列表项。
 * 不含规则、不含文件引用，只有展示所需的两档预签名 URL 与四个语义字段。
 */
export interface SmartAlbumItem {
  asset_id: string
  thumb_url: string
  preview_url: string
  capture_time: string | null
  upload_time: string
  favorite: boolean
}
