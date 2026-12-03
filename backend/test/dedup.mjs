/**
 * dedup.mjs — A06 感知哈希候选组纯函数门禁。
 * 只 require dist/dedup/phash.js：不起 Nest、不连库、不读时钟。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'
import path from 'node:path'

const require = createRequire(import.meta.url)
const ROOT = path.resolve(import.meta.dirname, '..')
const { normalizePhash, hammingDistance, buildDuplicateGroups } = require(path.join(ROOT, 'dist', 'dedup', 'phash.js'))

const H0 = '0000000000000000'
const H1 = '0000000000000001'
const H2 = '0000000000000003'
const H64 = 'ffffffffffffffff'

function row(id, hash, overrides = {}) {
  return {
    id,
    perceptual_hash: hash,
    bytes: 100,
    media_type: 'image/jpeg',
    favorite: false,
    captured_at: '2026-01-01T00:00:00.000Z',
    created_at: '2026-01-02T00:00:00.000Z',
    ...overrides
  }
}

test('normalizePhash：16 位 hex 归一为小写，非法值一律 null', () => {
  assert.equal(normalizePhash('ABCDEF0123456789'), 'abcdef0123456789')
  assert.equal(normalizePhash('  abcdef0123456789  '), 'abcdef0123456789')
  assert.equal(normalizePhash(''), null)
  assert.equal(normalizePhash(null), null)
  assert.equal(normalizePhash(123), null)
  assert.equal(normalizePhash('xyz'), null)
  assert.equal(normalizePhash('0'.repeat(15)), null)
  assert.equal(normalizePhash('0'.repeat(17)), null)
})

test('hammingDistance：0 / 单 bit / 全 64 bit 正确', () => {
  assert.equal(hammingDistance(H0, H0), 0)
  assert.equal(hammingDistance(H0, H1), 1)
  assert.equal(hammingDistance(H1, H2), 1)
  assert.equal(hammingDistance(H0, H64), 64)
  assert.throws(() => hammingDistance('bad', H0), /16 位 hex/)
})

test('buildDuplicateGroups：空输入与单例都不产候选组', () => {
  assert.deepEqual(buildDuplicateGroups([]), [])
  assert.deepEqual(buildDuplicateGroups([row('a', H0)]), [])
})

test('阈值边界：距离 = threshold 入组，> threshold 不入组', () => {
  assert.equal(buildDuplicateGroups([row('a', H0), row('b', H1)], 1).length, 1)
  assert.equal(buildDuplicateGroups([row('a', H0), row('b', H2)], 1).length, 0)
  assert.equal(buildDuplicateGroups([row('a', H0), row('b', H2)], 2).length, 1)
})

test('分组确定性：输入顺序不影响 group_id / asset_ids / max_distance', () => {
  const input = [row('c', H1), row('a', H0), row('b', H2), row('z', H64)]
  const forward = buildDuplicateGroups(input, 1)
  const backward = buildDuplicateGroups([...input].reverse(), 1)
  assert.deepEqual(forward, backward)
  assert.equal(forward.length, 1)
  assert.deepEqual(forward[0].asset_ids, ['a', 'b', 'c'])
  assert.equal(forward[0].max_distance, 2)
})

test('group_id 只由组内 asset_id 派生，不含 household_id / 对象键', () => {
  const g = buildDuplicateGroups([row('a', H0), row('b', H1)], 1)[0]
  assert.match(g.group_id, /^dup_[0-9a-f]{16}$/)
  assert.equal(g.group_id, buildDuplicateGroups([row('b', H1), row('a', H0)], 1)[0].group_id)
})

test('keep_advice：收藏优先，其次字节数，再按拍摄/上传时间', () => {
  const rows = [
    row('a', H0, { bytes: 999 }),
    row('b', H1, { bytes: 1, favorite: true }),
    row('c', H2, { bytes: 500 }),
    row('d', H64, { bytes: 10 })
  ]
  const g = buildDuplicateGroups(rows, 1)[0]
  assert.equal(g.keep_advice[0], 'b', '收藏必须最优先保留')
  assert.deepEqual(g.keep_advice.slice(1), ['a', 'c'])
  assert.equal(g.reclaimable_bytes, 999 + 500)
})

test('reclaimable_bytes：只统计建议保留项之外的字节，绝不为负', () => {
  const g = buildDuplicateGroups([
    row('a', H0, { bytes: 100 }),
    row('b', H1, { bytes: 300 })
  ], 1)[0]
  assert.equal(g.keep_advice[0], 'b')
  assert.equal(g.reclaimable_bytes, 100)
})

test('链式聚合允许传递，但 max_distance 如实回显组内最远距离', () => {
  const g = buildDuplicateGroups([
    row('a', '0000000000000000'),
    row('b', '000000000000000f'),
    row('c', '00000000000000ff')
  ], 4)[0]
  assert.equal(g.asset_ids.length, 3)
  assert.equal(g.max_distance, 8)
})

test('非法阈值直接抛错，防止把误判阈值静默写进候选组', () => {
  assert.throws(() => buildDuplicateGroups([], -1), /threshold/)
  assert.throws(() => buildDuplicateGroups([], 65), /threshold/)
  assert.throws(() => buildDuplicateGroups([], 1.5), /threshold/)
})
