/**
 * query-intent.ts — 时间 / 地点查询意图解析（纯函数，无 DB / 无 Nest）
 *
 * 产品口径（V1.6）：
 *   - 时间词从查询里剥离，转成半开区间 [start, end)；
 *   - 地点词只从本户已落库的粗地名里找，找不到就不加地点条件；
 *   - 不做拼音、不做模糊纠错、不猜地点。
 *
 * 支持的表达：2024年5月1日 / 2024年5月 / 2024年 / 2024-05 / 今天 / 昨天 /
 * 前天 / 上周 / 这周 / 上个月 / 这个月 / 今年 / 去年 / 前年 / 去年夏天。
 * 春节/中秋等农历节日首版不支持（需要农历表，不在这里塞假日期）。
 */

export interface TimeRange {
  start: Date
  end: Date
  label: string
}

export interface PlaceOption {
  name: string
  city: string
  district: string
}

export interface QueryIntent {
  /** 剥离时间/地点词后的剩余文本，交给词面/向量检索 */
  text: string
  timeRange: TimeRange | null
  /** 命中的规范地名（用于 SQL LIKE），没命中为 '' */
  place: string
}

const SEASONS: Record<string, [number, number]> = {
  春天: [3, 6],
  春季: [3, 6],
  夏天: [6, 9],
  夏季: [6, 9],
  秋天: [9, 12],
  秋季: [9, 12],
  冬天: [12, 15], // 12 月到次年 3 月，end 用 15 表示跨年
  冬季: [12, 15]
}

function dayStart(d: Date): Date {
  return new Date(d.getFullYear(), d.getMonth(), d.getDate(), 0, 0, 0, 0)
}

function addDays(d: Date, n: number): Date {
  const x = new Date(d)
  x.setDate(x.getDate() + n)
  return x
}

function monthRange(year: number, month1: number): TimeRange {
  const start = new Date(year, month1 - 1, 1, 0, 0, 0, 0)
  const end = new Date(year, month1, 1, 0, 0, 0, 0)
  return { start, end, label: `${year}年${month1}月` }
}

function yearRange(year: number): TimeRange {
  return {
    start: new Date(year, 0, 1, 0, 0, 0, 0),
    end: new Date(year + 1, 0, 1, 0, 0, 0, 0),
    label: `${year}年`
  }
}

function seasonRange(year: number, season: string, now: Date): TimeRange {
  const [sm, em] = SEASONS[season] || [1, 1]
  // 冬天：12 月到次年 3 月；1/2 月说「冬天」指的是上一年 12 月
  let y = year
  if (sm === 12 && now.getMonth() + 1 <= 2) y = year - 1
  const start = new Date(y, sm - 1, 1, 0, 0, 0, 0)
  const end = new Date(y, em === 15 ? 2 : em - 1, 1, 0, 0, 0, 0)
  if (em === 15) end.setFullYear(y + 1)
  return { start, end, label: `${y}年${season}` }
}

function relativeYear(word: string, now: Date): number {
  if (word === '去年') return now.getFullYear() - 1
  if (word === '前年') return now.getFullYear() - 2
  return now.getFullYear()
}

/**
 * 从文本里摘掉第一个时间词。命中返回 timeRange + 去掉该词的文本；
 * 没命中返回 null，文本原样。顺序 = 从具体到宽泛，避免「去年夏天」被「去年」先吃掉。
 */
export function parseTimeRange(
  input: string,
  now: Date = new Date()
): { timeRange: TimeRange; text: string } | null {
  const text = String(input || '')
  const strip = (re: RegExp, range: TimeRange): { timeRange: TimeRange; text: string } => ({
    timeRange: range,
    text: text.replace(re, ' ')
  })

  // 2024年5月1日 / 2024-05-01
  let m = /(\d{4})[年\-/](\d{1,2})[月\-/](\d{1,2})日?/.exec(text)
  if (m) {
    const y = +m[1]
    const mo = +m[2]
    const d = +m[3]
    if (mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
      const start = new Date(y, mo - 1, d, 0, 0, 0, 0)
      return strip(m[0] ? new RegExp(escapeRe(m[0])) : /$^/, {
        start,
        end: addDays(start, 1),
        label: `${y}年${mo}月${d}日`
      })
    }
  }

  // 去年5月 / 今年12月
  m = /(今年|去年|前年)(\d{1,2})月/.exec(text)
  if (m) {
    const y = relativeYear(m[1], now)
    const mo = +m[2]
    if (mo >= 1 && mo <= 12) return strip(new RegExp(escapeRe(m[0])), monthRange(y, mo))
  }

  // 2024年5月 / 2024-05
  m = /(\d{4})[年\-/](\d{1,2})月?/.exec(text)
  if (m) {
    const y = +m[1]
    const mo = +m[2]
    if (mo >= 1 && mo <= 12) return strip(new RegExp(escapeRe(m[0])), monthRange(y, mo))
  }

  // 2024年
  m = /(\d{4})年/.exec(text)
  if (m) return strip(new RegExp(escapeRe(m[0])), yearRange(+m[1]))

  // 去年夏天 / 今年春天 / 夏天
  m = /(今年|去年|前年)?(春天|春季|夏天|夏季|秋天|秋季|冬天|冬季)/.exec(text)
  if (m) {
    const y = m[1] ? relativeYear(m[1], now) : now.getFullYear()
    return strip(new RegExp(escapeRe(m[0])), seasonRange(y, m[2], now))
  }

  // 今天 / 昨天 / 前天
  m = /(今天|今日|昨天|昨日|前天)/.exec(text)
  if (m) {
    const base = dayStart(now)
    const offset = m[1] === '前天' ? -2 : /昨天|昨日/.test(m[1]) ? -1 : 0
    const start = addDays(base, offset)
    return strip(new RegExp(escapeRe(m[0])), {
      start,
      end: addDays(start, 1),
      label: m[1]
    })
  }

  // 上个月 / 这个月 / 本月
  m = /(上个月|上月|这个月|本月)/.exec(text)
  if (m) {
    const d = new Date(now.getFullYear(), now.getMonth(), 1)
    if (m[1].startsWith('上')) d.setMonth(d.getMonth() - 1)
    return strip(new RegExp(escapeRe(m[0])), monthRange(d.getFullYear(), d.getMonth() + 1))
  }

  // 上周 / 这周 / 本周
  m = /(上周|上星期|这周|本周|这星期)/.exec(text)
  if (m) {
    const base = dayStart(now)
    const dow = (base.getDay() + 6) % 7 // 周一=0
    const monday = addDays(base, -dow)
    const start = /^上/.test(m[1]) ? addDays(monday, -7) : monday
    return strip(new RegExp(escapeRe(m[0])), {
      start,
      end: addDays(start, 7),
      label: m[1]
    })
  }

  // 今年 / 去年 / 前年
  m = /(今年|去年|前年)/.exec(text)
  if (m) return strip(new RegExp(escapeRe(m[0])), yearRange(relativeYear(m[1], now)))

  // 5月（无年份：按今年）
  m = /(\d{1,2})月/.exec(text)
  if (m) {
    const mo = +m[1]
    if (mo >= 1 && mo <= 12) return strip(new RegExp(escapeRe(m[0])), monthRange(now.getFullYear(), mo))
  }

  return null
}

function escapeRe(s: string): string {
  return s.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
}

/** 从已知地名里找最长命中；同时生成「杭州市→杭州」「西湖区→西湖」这类别名 */
export function extractPlace(
  input: string,
  places: readonly PlaceOption[]
): { place: string; text: string } {
  const text = String(input || '')
  const candidates: { alias: string; place: string }[] = []
  for (const p of places) {
    const canonical = (p.name || p.city || p.district || '').trim()
    if (!canonical) continue
    const fields = [p.name, p.city, p.district].filter(Boolean).map((s) => String(s).trim())
    for (const f of fields) {
      candidates.push({ alias: f, place: canonical })
      const short = f.replace(/[市区县省]$/, '')
      if (short.length >= 2 && short !== f) candidates.push({ alias: short, place: canonical })
    }
  }
  candidates.sort((a, b) => b.alias.length - a.alias.length)
  for (const c of candidates) {
    const idx = text.indexOf(c.alias)
    if (idx >= 0) return { place: c.place, text: text.replace(c.alias, ' ') }
  }
  return { place: '', text }
}

/** 组合解析：时间 → 地点 → 剩余文本 */
export function parseIntent(
  input: string,
  places: readonly PlaceOption[] = [],
  now: Date = new Date()
): QueryIntent {
  const t = parseTimeRange(input, now)
  const afterTime = t ? t.text : String(input || '')
  const p = extractPlace(afterTime, places)
  const text = p.text.replace(/\s+/g, ' ').trim()
  return {
    text,
    timeRange: t ? t.timeRange : null,
    place: p.place
  }
}
