/**
 * geo.service.ts — 逆地理：坐标 → 城市/区县粗地名
 *
 * 产品边界（V1.6）：
 *   - 只返回 name / city / district，不返回街道、门牌、POI；
 *   - 坐标先四舍五入到 2 位小数（约 1km）再使用，调用结束即丢弃；
 *   - 失败一律返回空地名，不抛 5xx、不阻断上传；
 *   - 不落库坐标，日志只记四舍五入后的网格与耗时。
 *
 * provider：
 *   mock    — 本地城市中心最近邻（只给城市名，供无 key 的开发真机跑通链路）
 *   amap    — 高德 WebService regeo
 *   tencent — 腾讯位置服务 geocoder
 */
import { Injectable, Logger } from '@nestjs/common'
import { Db } from '../common/db'

export interface Place {
  name: string
  city: string
  district: string
}

interface CityCenter {
  city: string
  lat: number
  lng: number
}

/** 开发态最近邻城市表：只覆盖常见城市，命中不了就返回空，不猜。 */
const CITY_CENTERS: CityCenter[] = [
  { city: '北京市', lat: 39.9042, lng: 116.4074 },
  { city: '上海市', lat: 31.2304, lng: 121.4737 },
  { city: '杭州市', lat: 30.2741, lng: 120.1551 },
  { city: '南京市', lat: 32.0603, lng: 118.7969 },
  { city: '苏州市', lat: 31.2989, lng: 120.5853 },
  { city: '广州市', lat: 23.1291, lng: 113.2644 },
  { city: '深圳市', lat: 22.5431, lng: 114.0579 },
  { city: '成都市', lat: 30.5728, lng: 104.0668 },
  { city: '重庆市', lat: 29.5630, lng: 106.5516 },
  { city: '武汉市', lat: 30.5928, lng: 114.3055 },
  { city: '西安市', lat: 34.3416, lng: 108.9398 },
  { city: '长沙市', lat: 28.2282, lng: 112.9388 },
  { city: '青岛市', lat: 36.0671, lng: 120.3826 },
  { city: '厦门市', lat: 24.4798, lng: 118.0894 },
  { city: '昆明市', lat: 25.0389, lng: 102.7183 },
  { city: '三亚市', lat: 18.2528, lng: 109.5119 },
  { city: '哈尔滨市', lat: 45.8038, lng: 126.5349 },
  { city: '沈阳市', lat: 41.8057, lng: 123.4315 },
  { city: '郑州市', lat: 34.7466, lng: 113.6254 },
  { city: '天津市', lat: 39.0842, lng: 117.2009 }
]

const EMPTY: Place = { name: '', city: '', district: '' }
const CACHE_TTL_MS = 24 * 60 * 60 * 1000
const FAIL_TTL_MS = 5 * 60 * 1000
const MAX_CACHE = 2048

/** 只取城市+区县，绝不把 formatted_address/street 带出去 */
export function composePlace(city: string, district: string): Place {
  const c = String(city || '').trim()
  const d = String(district || '').trim()
  if (!c && !d) return { ...EMPTY }
  // 直辖市常见 province=北京市、city=[]；此时 city 由调用方回退到 province
  const name = c && d ? c + d : c || d
  return { name, city: c, district: d }
}

/** 高德 regeocode 解析（纯函数，单测直接打） */
export function parseAmap(body: any): Place {
  const rg = body && body.regeocode
  const ac = rg && rg.addressComponent
  if (!ac || Array.isArray(ac)) return { ...EMPTY }
  const province = typeof ac.province === 'string' ? ac.province : ''
  const city = typeof ac.city === 'string' && ac.city ? ac.city : province
  const district = typeof ac.district === 'string' ? ac.district : ''
  return composePlace(city, district)
}

/** 腾讯 geocoder 解析（纯函数） */
export function parseTencent(body: any): Place {
  const ac = body && body.result && body.result.address_component
  if (!ac) return { ...EMPTY }
  const province = typeof ac.province === 'string' ? ac.province : ''
  const city = typeof ac.city === 'string' && ac.city ? ac.city : province
  const district = typeof ac.district === 'string' ? ac.district : ''
  return composePlace(city, district)
}

/** 开发态最近邻：1.5 度内才认，否则空；只给城市名，不编区县 */
export function nearestCity(lat: number, lng: number): Place {
  let best: CityCenter | null = null
  let bestD = Infinity
  for (const c of CITY_CENTERS) {
    const dLat = lat - c.lat
    const dLng = lng - c.lng
    const d = dLat * dLat + dLng * dLng
    if (d < bestD) {
      bestD = d
      best = c
    }
  }
  if (!best || bestD > 1.5 * 1.5) return { ...EMPTY }
  return { name: best.city, city: best.city, district: '' }
}

@Injectable()
export class GeoService {
  private readonly logger = new Logger('geo')
  private readonly cache = new Map<string, { place: Place; expires: number }>()

  constructor(private readonly db: Db) {}

  /** 关闭地点索引时清空本户已落库的粗地名；坐标本来就没有，无需清 */
  async clearPlaces(householdId: string): Promise<{ cleared: number }> {
    const rows = await this.db.query<any>(
      `UPDATE assets
          SET place_name = '', place_city = '', place_district = '', place_source = ''
        WHERE household_id = $1 AND deleted_at IS NULL
          AND (place_name <> '' OR place_city <> '' OR place_district <> '' OR place_source <> '')
        RETURNING id`,
      [householdId]
    )
    this.logger.log(`geo_places_cleared household=${householdId} count=${rows.length}`)
    return { cleared: rows.length }
  }

  async reverse(rawLat: number, rawLng: number): Promise<Place> {
    const lat = Math.round(rawLat * 100) / 100
    const lng = Math.round(rawLng * 100) / 100
    const key = `${lat.toFixed(2)},${lng.toFixed(2)}`
    const hit = this.cache.get(key)
    if (hit && hit.expires > Date.now()) return hit.place

    const provider = String(process.env.GEO_PROVIDER || 'mock').trim().toLowerCase()
    const started = Date.now()
    let place: Place = { ...EMPTY }
    try {
      if (provider === 'amap') place = await this.callAmap(lat, lng)
      else if (provider === 'tencent') place = await this.callTencent(lat, lng)
      else place = nearestCity(lat, lng)
    } catch (e: any) {
      this.logger.warn(`geo_fail provider=${provider} grid=${key} err=${e?.message || e}`)
      place = { ...EMPTY }
    }

    if (this.cache.size > MAX_CACHE) {
      for (const [k, v] of this.cache) {
        if (v.expires <= Date.now()) this.cache.delete(k)
      }
    }
    this.cache.set(key, {
      place,
      expires: Date.now() + (place.city ? CACHE_TTL_MS : FAIL_TTL_MS)
    })
    this.logger.log(
      `geo_reverse provider=${provider} grid=${key} city=${place.city || '-'} ms=${Date.now() - started}`
    )
    return place
  }

  private async callAmap(lat: number, lng: number): Promise<Place> {
    const key = String(process.env.GEO_API_KEY || '').trim()
    if (!key) throw new Error('GEO_API_KEY 未配置')
    const url =
      'https://restapi.amap.com/v3/geocode/regeo?location=' +
      `${lng},${lat}&key=${encodeURIComponent(key)}&extensions=base&output=json`
    const body = await this.fetchJson(url)
    if (String(body?.status) !== '1') throw new Error(`amap_status_${body?.status || 'unknown'}`)
    return parseAmap(body)
  }

  private async callTencent(lat: number, lng: number): Promise<Place> {
    const key = String(process.env.GEO_API_KEY || '').trim()
    if (!key) throw new Error('GEO_API_KEY 未配置')
    const url =
      'https://apis.map.qq.com/ws/geocoder/v1/?location=' +
      `${lat},${lng}&key=${encodeURIComponent(key)}&get_poi=0`
    const body = await this.fetchJson(url)
    if (Number(body?.status) !== 0) throw new Error(`tencent_status_${body?.status ?? 'unknown'}`)
    return parseTencent(body)
  }

  private async fetchJson(url: string): Promise<any> {
    const timeout = Number(process.env.GEO_TIMEOUT_MS || 1500)
    const ac = new AbortController()
    const timer = setTimeout(() => ac.abort(), Math.max(200, timeout))
    try {
      const res = await fetch(url, { signal: ac.signal })
      if (!res.ok) throw new Error(`http_${res.status}`)
      return await res.json()
    } finally {
      clearTimeout(timer)
    }
  }
}
