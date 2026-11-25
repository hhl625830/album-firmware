/**
 * labels.mjs — 语义标签装配纯函数单测（caption/tags → search_text）
 *
 * 只 require dist/search/label-text.js：不起 Nest、不连库、不读时钟。
 * 这些断言是 confirm 与 scripts/label_assets.mjs 共同的地基，任何一条红都意味着
 * 「接口能写进去的文本」和「脚本能写进去的文本」开始分叉。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'
import path from 'node:path'

const require = createRequire(import.meta.url)
const ROOT = path.resolve(import.meta.dirname, '..')
const { LABEL_LIMITS, buildSearchText } = require(path.join(ROOT, 'dist', 'search', 'label-text.js'))

/** 码点长度（不是 .length）：本文件所有长度断言都按码点，与实现口径一致 */
const cp = (s) => Array.from(s).length

/** 断言抛的是 400 INVALID_ARGUMENT（契约只认 code，不认 message 文案） */
function assertBadRequest(fn, hint) {
  let err = null
  try {
    fn()
  } catch (e) {
    err = e
  }
  assert.ok(err, `${hint}：应当抛错，实际正常返回`)
  assert.equal(err.status, 400, `${hint}：status 应为 400`)
  assert.equal(err.code, 'INVALID_ARGUMENT', `${hint}：code 应为 INVALID_ARGUMENT`)
}

/* ==================== 上限常量 ==================== */

test('LABEL_LIMITS 数值与冻结语义正确（200 / 12 / 32 / 512）', () => {
  assert.equal(LABEL_LIMITS.caption, 200)
  assert.equal(LABEL_LIMITS.tags, 12)
  assert.equal(LABEL_LIMITS.tag, 32)
  assert.equal(LABEL_LIMITS.searchText, 512)
  assert.equal(Object.isFrozen(LABEL_LIMITS), true, '常量表必须冻结，避免运行期被改口径')
})

/* ==================== 空输入 → null（保持兜底，不写库） ==================== */

test('caption 与 tags 全空 → null（调用方不得写 asset_index）', () => {
  assert.equal(buildSearchText(undefined, undefined), null)
  assert.equal(buildSearchText(null, null), null)
  assert.equal(buildSearchText('', []), null)
  assert.equal(buildSearchText('   ', []), null)
  assert.equal(buildSearchText(undefined, []), null)
  assert.equal(buildSearchText(null, undefined), null)
  // 只剩控制字符 = 没有有效内容，同样必须返回 null，不能写一行空文本进库
  assert.equal(buildSearchText('\x00\x01\x1f\x7f', []), null)
  // 全是空白的 tags 项被丢弃后也等于没填
  assert.equal(buildSearchText('', ['', '   ', '\t']), null)
})

/* ==================== 正常装配 ==================== */

test('只有 caption：text 就等于清洗后的 caption，tags 为空数组', () => {
  const out = buildSearchText('海边的落日', [])
  assert.deepEqual(out, { text: '海边的落日', tags: [] })
})

test('只有 tags：text 是 tags 空格拼接，去重/清洗后按原顺序保留', () => {
  const out = buildSearchText(null, ['海边', ' 日落 ', '海边'])
  assert.deepEqual(out.tags, ['海边', '日落'])
  assert.equal(out.text, '海边 日落')
})

test('caption + tags 拼接顺序恒为「caption 在前，tags 在后」', () => {
  const out = buildSearchText('秋千 蒲公英', ['后院', '儿童'])
  assert.equal(out.text, '秋千 蒲公英 后院 儿童')
  assert.deepEqual(out.tags, ['后院', '儿童'])
})

/* ==================== 字符清洗 ==================== */

test('控制字符被替换为空格而非删除（A\\x00B 不能粘成 AB）', () => {
  assert.equal(buildSearchText('A\x00B', []).text, 'A B')
  assert.equal(buildSearchText('海边\x07日落', []).text, '海边 日落')
})

test('换行/制表/多空格统一折叠为单空格并 trim', () => {
  const out = buildSearchText('  海边 \n\t 日落   ', [])
  assert.equal(out.text, '海边 日落')
  assert.equal(buildSearchText('\n\n  山   \n', []).text, '山')
})

test('全角空格也算空白（\\s 覆盖 U+3000），不会被留在文本里', () => {
  assert.equal(buildSearchText('海边\u3000\u3000日落', []).text, '海边 日落')
})

/* ==================== 长度限制（按码点） ==================== */

test('caption 恰好 200 字保留，201 字截断到 200', () => {
  const ok = '海'.repeat(200)
  assert.equal(buildSearchText(ok, []).text, ok)
  const over = '海'.repeat(201)
  assert.equal(cp(buildSearchText(over, []).text), 200)
})

test('中文按码点计而非字节：200 个汉字不被误截（UTF-8 下是 600 字节）', () => {
  const text = '海'.repeat(200)
  assert.equal(Buffer.byteLength(text, 'utf8'), 600, '前提：UTF-8 下 1 汉字 = 3 字节')
  assert.equal(buildSearchText(text, []).text, text, '按字节判长会在这里误杀')
})

test('emoji 按码点计：200 个 emoji 通过（UTF-16 length 是 400）', () => {
  const text = '🌊'.repeat(200)
  assert.equal(text.length, 400, '前提：emoji 在 JS 里占 2 个 UTF-16 unit')
  const out = buildSearchText(text, [])
  assert.equal(cp(out.text), 200, '码点计长 → 200 通过')
  // 截断也不能把代理对切成半个字符（Array.from 保证）
  assert.equal(cp(buildSearchText('🌊'.repeat(201), []).text), 200)
})

test('单条 tag 限 32 码点，超长静默截断（不失败）', () => {
  const long = 'a'.repeat(40)
  const out = buildSearchText(null, [long])
  assert.equal(out.tags.length, 1)
  assert.equal(cp(out.tags[0]), 32)
  assert.equal(out.text, 'a'.repeat(32))
})

test('tags 最多 12 条，第 13 条起静默丢弃（超出是量的问题，不该让上传失败）', () => {
  const input = Array.from({ length: 20 }, (_, i) => `t${i}`)
  const out = buildSearchText(null, input)
  assert.equal(out.tags.length, 12)
  assert.equal(out.tags[0], 't0')
  assert.equal(out.tags[11], 't11')
  assert.equal(out.tags.includes('t12'), false)
})

test('去重后不足 12 条时不会因为「原始数组超 12」而少写', () => {
  const input = ['a', 'a', 'a', 'b', 'b', 'c', 'd']
  const out = buildSearchText(null, input)
  assert.deepEqual(out.tags, ['a', 'b', 'c', 'd'])
})

test('拼出的 search_text 限 512 码点：200 caption + 12×32 tags 必被截到 512', () => {
  const caption = '海'.repeat(200)
  // 12 条互不相同的 32 码点标签，避免被去重后长度不达上限
  const tags = Array.from({ length: 12 }, (_, i) => String.fromCharCode(97 + i).repeat(32))
  const out = buildSearchText(caption, tags)
  assert.equal(out.tags.length, 12, '前提：12 条都要保留')
  assert.equal(cp(out.text), 512)
  // 截断后不留尾随空格
  assert.equal(out.text, out.text.trim())
})

/* ==================== 类型校验：错就是 400，不猜 ==================== */

test('tags 非数组 → 400 INVALID_ARGUMENT（字符串/数字/对象/布尔都不接受）', () => {
  for (const bad of ['海边', 1, true, {}, { 0: 'a' }]) {
    assertBadRequest(() => buildSearchText(null, bad), `tags=${JSON.stringify(bad)}`)
  }
})

test('tags 中任一项非字符串 → 400（第 13 项也要校验，不能因为超条数就跳过类型检查）', () => {
  assertBadRequest(() => buildSearchText(null, ['海边', 1]), 'tags 含数字')
  assertBadRequest(() => buildSearchText(null, [null]), 'tags 含 null')
  assertBadRequest(() => buildSearchText(null, [['海边']]), 'tags 含数组')
  const many = Array.from({ length: 13 }, (_, i) => `t${i}`)
  many[12] = 12345
  assertBadRequest(() => buildSearchText(null, many), '第 13 项是数字')
})

test('caption 非字符串 → 400（不静默 String(obj) 把 [object Object] 写进检索文本）', () => {
  assertBadRequest(() => buildSearchText(123, []), 'caption=number')
  assertBadRequest(() => buildSearchText({ a: 1 }, []), 'caption=object')
  assertBadRequest(() => buildSearchText(['海边'], []), 'caption=array')
})

/* ==================== 不被注入影响 ==================== */

test('household_id 之类字段不会进入 search_text（只吃 caption/tags 两个形参）', () => {
  const out = buildSearchText('海边', ['日落'])
  assert.equal(out.text, '海边 日落')
  assert.equal(out.text.includes('household'), false)
  assert.deepEqual(Object.keys(out).sort(), ['tags', 'text'])
})

test('同一输入两次调用结果完全一致（纯函数，无时钟/无随机）', () => {
  const a = buildSearchText('海边 日落', ['度假', '夏日'])
  const b = buildSearchText('海边 日落', ['度假', '夏日'])
  assert.deepEqual(a, b)
})

test('label_source 无关性：唯一装配点只感知 caption/tags，不感知文字作者', () => {
  // auto / vlm / user / manual 四种来源都由调用方在 SQL 侧决定；
  // buildSearchText 的签名与输出里都不该出现来源字段，否则两处口径会分叉。
  for (const source of ['auto', 'vlm', 'user', 'manual']) {
    const out = buildSearchText('孩子的周岁宴', ['家庭', '纪念日'])
    assert.deepEqual(out, { text: '孩子的周岁宴 家庭 纪念日', tags: ['家庭', '纪念日'] })
    assert.equal(Object.keys(out).includes('label_source'), false, `${source} 不该影响装配结果`)
    assert.equal(Object.keys(out).includes('source'), false, `${source} 不该影响装配结果`)
  }
})
