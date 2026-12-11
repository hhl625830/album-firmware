/**
 * search-lexical.mjs — 词面匹配纯函数测试（QA / T05）
 *
 * 只测 dist 里的纯函数：无 Nest / 无 DB / 无时钟，因此每条断言都可精确复现。
 * 覆盖 P0-1 的计分与排序内核、P0-3 的确定性、启动自检 resolveSearchConfig。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'

const require = createRequire(import.meta.url)
const { normalize, tokenize, score, rank, rankBm25, reciprocalRankFusion } = require('../dist/search/lexical.js')
const { demoTextFor, DEMO_VOCAB, STOPWORDS, SYNONYMS } = require('../dist/search/vocab.js')
const {
  resolveSearchConfig,
  ENGINE,
  DEGRADED_FROM,
  MAX_EFFECTIVE_TOP_K
} = require('../dist/search/search.types.js')

/* ---------------- 导出与常量 ---------------- */

test('词面模块导出齐全', () => {
  assert.equal(typeof normalize, 'function')
  assert.equal(typeof tokenize, 'function')
  assert.equal(typeof score, 'function')
  assert.equal(typeof rank, 'function')
  assert.equal(typeof demoTextFor, 'function')
  assert.ok(Array.isArray(DEMO_VOCAB) && DEMO_VOCAB.length === 12)
  assert.ok(Array.isArray(STOPWORDS))
  assert.ok(SYNONYMS && typeof SYNONYMS === 'object')
  assert.equal(ENGINE.MOCK_LEXICAL, 'mock-lexical')
  assert.equal(DEGRADED_FROM.NONE, null)
  assert.equal(DEGRADED_FROM.HYBRID, 'hybrid')
})

/* ---------------- normalize：去标点 / 去停用词 / 折空白 ---------------- */

test('normalize 去标点并小写', () => {
  assert.equal(normalize('Hello, WORLD!'), 'hello world')
  assert.equal(normalize('找海边的照片'), '海边')
  assert.equal(normalize('  找  海边  的照片  '), '海边')
})

test('normalize 对中文串内部的停用词按子串剥离', () => {
  // 中文没有空格，「的/找/照片」必须能从串内部去掉，否则「找海边的照片」永远命中不了
  assert.equal(normalize('帮我找一下猫咪的照片'), '猫咪')
  assert.equal(normalize('给我一张海边照片'), '海边')
})

test('normalize 对空与非字符串输入安全', () => {
  assert.equal(normalize(''), '')
  assert.equal(normalize(null), '')
})

/* ---------------- tokenize：中文 2-gram / 英文整词 / 同义词 / 去重 ---------------- */

test('tokenize 中文按 2-gram 滑窗，单字保留', () => {
  assert.deepEqual(tokenize('火箭发射'), ['火箭', '箭发', '发射'])
  assert.deepEqual(tokenize('猫'), ['猫'])
})

test('tokenize 英文按空白整词', () => {
  assert.deepEqual(tokenize('hello WORLD!'), ['hello', 'world'])
})

test('tokenize 同义词归一并去重', () => {
  assert.deepEqual(tokenize('找海边'), ['海边'])
  assert.deepEqual(tokenize('沙滩'), ['海边'])
  assert.deepEqual(tokenize('海滩 海边'), ['海边']) // 两变体归一后去重
  assert.deepEqual(tokenize('猫咪'), ['猫'])
  assert.deepEqual(tokenize('小猫 猫'), ['猫'])
})

/* ---------------- score：命中数 / 总 token 数 ---------------- */

test('score 公式：全命中=1，部分命中按比例，零命中=0', () => {
  const q = tokenize('火箭发射') // 3 个 token
  assert.equal(score(q, '火箭 发射 航天'), 2 / 3)
  assert.equal(score(q, '火箭 箭发 发射'), 1)
  assert.equal(score(q, '海边 沙滩'), 0)
})

test('score 的 search_text 侧也做同义词归一', () => {
  // query「海边」命中只写了「沙滩」的种子文本
  assert.equal(score(tokenize('找海边'), '沙滩 度假'), 1)
  assert.equal(score(tokenize('找猫'), '猫咪 小猫 沙发'), 1)
})

test('score 对空 token 集合返回 0（not_found 的判据）', () => {
  assert.equal(score([], '任意文本'), 0)
  assert.equal(score(tokenize('找的照片'), '海边'), 0)
})

/* ---------------- rank：排序 / low_confidence / topK ---------------- */

function rows() {
  return [
    { id: 'a', created_at: '2025-01-01T00:00:00Z', search_text: '海边 沙滩' },
    { id: 'b', created_at: '2025-01-03T00:00:00Z', search_text: '猫咪 猫' },
    { id: 'c', created_at: '2025-01-01T00:00:00Z', search_text: '海边' },
    { id: 'd', created_at: '2025-01-05T00:00:00Z', search_text: '火箭 发射' }
  ]
}

test('rank 剔除 score=0 的行', () => {
  const hit = rank(tokenize('找海边'), rows(), 9)
  assert.deepEqual(hit.map((h) => h.id).sort(), ['a', 'c'])
})

test('rank 同分按 created_at DESC，再按 id DESC 稳定倒序', () => {
  // a 与 c 同分同时间，id 倒序 → c 在前
  const hit = rank(tokenize('找海边'), rows(), 9)
  assert.deepEqual(hit.map((h) => h.id), ['c', 'a'])
})

test('rank 的 score 降序高于时间序（新但低分不得压旧但高分）', () => {
  const data = [
    { id: 'new', created_at: '2025-02-01T00:00:00Z', search_text: '海边' },
    {
      id: 'old',
      created_at: '2025-01-01T00:00:00Z',
      search_text: '海边 沙滩 海滩 海浪 度假 落日'
    }
  ]
  // query 两 token（海边 / 海浪，不做同义词折叠）：new 命中 1/2=0.5，old 命中 2/2=1 → old 在前
  const hit = rank(tokenize('海边 海浪'), data, 9)
  assert.deepEqual(hit.map((h) => h.id), ['old', 'new'])
})

test('rank 遵守调用方传入的 topK（内核 clamp 由 SearchService 负责）', () => {
  const hit = rank(tokenize('找海边'), rows(), 1)
  assert.equal(hit.length, 1)
  assert.equal(hit[0].id, 'c')
})

test('rank 的 low_confidence = score < 0.5', () => {
  const hit = rank(tokenize('火箭发射'), rows(), 9) // score=2/3 → false
  assert.equal(hit[0].low_confidence, false)
  const low = rank(tokenize('火箭发射'), [{ id: 'x', created_at: '2025-01-01', search_text: '火箭' }], 9)
  assert.equal(low[0].low_confidence, true) // 1/3 < 0.5
})

test('BM25 用词频排序，同时保留原有 overlap score 语义', () => {
  const hits = rankBm25(
    tokenize('beach trip'),
    [
      { id: 'short', created_at: '2025-01-01', search_text: 'beach trip' },
      { id: 'repeat', created_at: '2025-01-01', search_text: 'beach beach beach trip trip' }
    ],
    2
  )
  assert.deepEqual(hits.map((hit) => hit.id), ['repeat', 'short'])
  assert.deepEqual(hits.map((hit) => hit.score), [1, 1])
  assert.deepEqual(hits.map((hit) => hit.low_confidence), [false, false])
})

test('BM25 对无关长文本做长度归一化', () => {
  const hits = rankBm25(
    tokenize('beach trip'),
    [
      { id: 'long', created_at: '2025-01-02', search_text: 'beach trip filler filler filler filler filler filler' },
      { id: 'short', created_at: '2025-01-01', search_text: 'beach trip' }
    ],
    2
  )
  assert.deepEqual(hits.map((hit) => hit.id), ['short', 'long'])
})

test('BM25 稀有查询词的 IDF 高于常见词', () => {
  const hits = rankBm25(
    tokenize('beach sunset'),
    [
      { id: 'common', created_at: '2025-01-03', search_text: 'beach' },
      { id: 'rare', created_at: '2025-01-01', search_text: 'sunset' },
      { id: 'other-common', created_at: '2025-01-02', search_text: 'beach filler' }
    ],
    2
  )
  assert.deepEqual(hits.map((hit) => hit.id), ['rare', 'common'])
})

test('RRF 优先兼具语义与词面排名的结果，重复命中保留主列表分数', () => {
  const hits = reciprocalRankFusion(
    [
      { id: 'semantic', score: 0.99, low_confidence: false },
      { id: 'shared', score: 0.7, low_confidence: false }
    ],
    [
      { id: 'shared', score: 1, low_confidence: false },
      { id: 'lexical', score: 0.8, low_confidence: false }
    ],
    2
  )
  assert.deepEqual(hits, [
    { id: 'shared', score: 0.7, low_confidence: false },
    { id: 'semantic', score: 0.99, low_confidence: false }
  ])
})

test('RRF 排名同分时按 asset_id 倒序稳定排序', () => {
  const hits = reciprocalRankFusion(
    [{ id: 'z', score: 1, low_confidence: false }],
    [{ id: 'a', score: 1, low_confidence: false }],
    2
  )
  assert.deepEqual(hits.map((hit) => hit.id), ['z', 'a'])
})

test('RRF 保留扫描截断造成的 low_confidence', () => {
  const [hit] = reciprocalRankFusion(
    [{ id: 'truncated', score: 1, low_confidence: true }],
    [{ id: 'truncated', score: 1, low_confidence: true }],
    1
  )
  assert.equal(hit.low_confidence, true)
})

/* ---------------- 确定性 / not_found 可复现（P0-3） ---------------- */

test('同一 query 的 normalize / tokenize / score / rank 三次完全一致', () => {
  const q = '找一下去年在海边拍的照片'
  const data = rows()
  for (let i = 0; i < 3; i++) {
    assert.equal(normalize(q), normalize(q))
    assert.deepEqual(tokenize(q), tokenize(q))
    assert.deepEqual(rank(tokenize(q), data, 9), rank(tokenize(q), data, 9))
  }
})

test('真无匹配时 rank 恒为空（not_found 可稳定复现，不用最近照片兜底）', () => {
  for (let i = 0; i < 3; i++) {
    assert.deepEqual(rank(tokenize('找火箭发射'), rows().filter((r) => r.id !== 'd'), 9), [])
  }
})

/* ---------------- demoTextFor：确定性兜底词表 ---------------- */

test('demoTextFor 对同一 sha 恒定，且 e2e 既有资产落在海边主题', () => {
  const sha = '2664803a6995ecf6e235acc0c68f4af252407ddfa1d7f6190541dc1739a4aec3'
  assert.equal(demoTextFor(sha), DEMO_VOCAB[6])
  assert.match(demoTextFor(sha), /海边/)
  assert.equal(demoTextFor(sha), demoTextFor(sha))
})

test('demoTextFor 非 hex 输入确定性落到第 0 条，不抛错', () => {
  assert.equal(demoTextFor('zzzz'), DEMO_VOCAB[0])
  assert.equal(demoTextFor(null), DEMO_VOCAB[0])
  assert.equal(demoTextFor(''), DEMO_VOCAB[0])
})

test('评测集可控 sha 前缀映射到预期的主题桶', () => {
  assert.equal(demoTextFor('00000006' + '0'.repeat(56)), DEMO_VOCAB[6]) // 海边
  assert.equal(demoTextFor('00000001' + '0'.repeat(56)), DEMO_VOCAB[1]) // 猫
  assert.equal(demoTextFor('00000007' + '0'.repeat(56)), DEMO_VOCAB[7]) // 火箭
})

/* ---------------- 启动自检 resolveSearchConfig（P0-4） ---------------- */

test('默认组合：mock + mock-lexical，topK 上限 9', () => {
  const cfg = resolveSearchConfig({ INDEX_MODE: 'mock' })
  assert.equal(cfg.index_mode, 'mock')
  assert.equal(cfg.search_engine, ENGINE.MOCK_LEXICAL)
  assert.equal(cfg.effective_top_k, MAX_EFFECTIVE_TOP_K)
  assert.equal(cfg.effective_top_k, 9)
  assert.equal(cfg.embed_dim, 512)
})

test('stub-recent 旧别名被接受并归一为 mock-lexical（不进响应）', () => {
  const cfg = resolveSearchConfig({ INDEX_MODE: 'mock', SEARCH_ENGINE: 'stub-recent' })
  assert.equal(cfg.search_engine, ENGINE.MOCK_LEXICAL)
  assert.notEqual(cfg.search_engine, 'stub-recent')
})

test('real + hybrid 是合法真模式组合', () => {
  const cfg = resolveSearchConfig({ INDEX_MODE: 'real', SEARCH_ENGINE: 'hybrid', EMBED_DIM: '768' })
  assert.equal(cfg.index_mode, 'real')
  assert.equal(cfg.search_engine, ENGINE.HYBRID)
  assert.equal(cfg.embed_dim, 768)
})

test('mock + hybrid 配置矛盾 → 启动失败', () => {
  assert.throws(
    () => resolveSearchConfig({ INDEX_MODE: 'mock', SEARCH_ENGINE: 'hybrid' }),
    /配置矛盾/
  )
})

test('real + 缺省引擎 → 启动失败', () => {
  assert.throws(() => resolveSearchConfig({ INDEX_MODE: 'real' }), /配置矛盾/)
})

test('引擎名乱码 → 启动失败，不静默跑桩', () => {
  assert.throws(
    () => resolveSearchConfig({ INDEX_MODE: 'mock', SEARCH_ENGINE: 'hybrd' }),
    /非法 SEARCH_ENGINE/
  )
})

test('INDEX_MODE 乱码 → 启动失败', () => {
  assert.throws(() => resolveSearchConfig({ INDEX_MODE: 'MOCKK' }), /非法 INDEX_MODE/)
})
