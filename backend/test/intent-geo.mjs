/**
 * intent-geo.mjs — V1.6 纯函数：时间/地点查询解析 + 逆地理解析
 *
 * 不连 DB、不连网络；只锁「词怎么变成区间/地名」和「外部响应怎么变粗地名」。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { parseIntent, parseTimeRange } from '../dist/search/query-intent.js'
import { composePlace, nearestCity, parseAmap, parseTencent } from '../dist/geo/geo.service.js'

const NOW = new Date(2026, 11, 9, 12, 0, 0) // 2026-12-09 12:00 本地时间

function ymd(d) {
  return [d.getFullYear(), d.getMonth() + 1, d.getDate()]
}

test('去年夏天：区间 = 2025-06-01..2025-09-01，文本剥离', () => {
  const out = parseIntent('去年夏天 海边', [], NOW)
  assert.deepEqual(ymd(out.timeRange.start), [2025, 6, 1])
  assert.deepEqual(ymd(out.timeRange.end), [2025, 9, 1])
  assert.equal(out.text, '海边')
})

test('2024年5月：整月区间；2024年5月1日：单日区间', () => {
  const m = parseTimeRange('2024年5月 猫', NOW)
  assert.deepEqual(ymd(m.timeRange.start), [2024, 5, 1])
  assert.deepEqual(ymd(m.timeRange.end), [2024, 6, 1])

  const d = parseTimeRange('2024年5月1日 猫', NOW)
  assert.deepEqual(ymd(d.timeRange.start), [2024, 5, 1])
  assert.deepEqual(ymd(d.timeRange.end), [2024, 5, 2])
})

test('今天/昨天/前天按本地日界', () => {
  assert.deepEqual(ymd(parseTimeRange('今天', NOW).timeRange.start), [2026, 12, 9])
  assert.deepEqual(ymd(parseTimeRange('昨天', NOW).timeRange.start), [2026, 12, 8])
  assert.deepEqual(ymd(parseTimeRange('前天', NOW).timeRange.start), [2026, 12, 7])
})

test('地点：已知粗地名最长命中，杭州/西湖都归一到完整地名', () => {
  const places = [{ name: '杭州市西湖区', city: '杭州市', district: '西湖区' }]
  const a = parseIntent('杭州 去年', places, NOW)
  assert.equal(a.place, '杭州市西湖区')
  assert.equal(a.text, '')

  const b = parseIntent('西湖 猫', places, NOW)
  assert.equal(b.place, '杭州市西湖区')
  assert.equal(b.text, '猫')
})

test('地点：没有已知地名就不猜', () => {
  const out = parseIntent('杭州 猫', [], NOW)
  assert.equal(out.place, '')
  assert.equal(out.text, '杭州 猫')
})

test('高德/腾讯响应只取城市+区县，不带街道', () => {
  const amap = parseAmap({
    regeocode: {
      formatted_address: '浙江省杭州市西湖区某街道 1 号',
      addressComponent: { province: '浙江省', city: '杭州市', district: '西湖区' }
    }
  })
  assert.deepEqual(amap, { name: '杭州市西湖区', city: '杭州市', district: '西湖区' })

  const tencent = parseTencent({
    result: {
      address: '浙江省杭州市西湖区某街道 1 号',
      address_component: { province: '浙江省', city: '杭州市', district: '西湖区' }
    }
  })
  assert.deepEqual(tencent, { name: '杭州市西湖区', city: '杭州市', district: '西湖区' })
})

test('直辖市：city 为空时回退 province；不猜区县', () => {
  const p = parseAmap({
    regeocode: { addressComponent: { province: '北京市', city: '北京市', district: '朝阳区' } }
  })
  assert.equal(p.name, '北京市朝阳区')
  assert.equal(p.city, '北京市')

  const q = composePlace('北京市', '')
  assert.deepEqual(q, { name: '北京市', city: '北京市', district: '' })
})

test('开发态最近邻：杭州坐标命中杭州，远洋坐标返回空', () => {
  assert.equal(nearestCity(30.25, 120.16).city, '杭州市')
  assert.equal(nearestCity(0, 0).city, '')
})
