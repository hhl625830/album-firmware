/**
 * search-service.mjs — SearchService / IndexerService 内核测试（QA / T05）
 *
 * 用可控的假 Db / 假 EmbeddingClient 直接驱动真实编译产物，目的不是跑 HTTP，
 * 而是把**正常路径无法构造的故障与串户现场**摆到 SearchService 面前：
 *   - 五类跨户红队（含「SQL 忘了户过滤」与「向量 post-filter 被污染」）；
 *   - ai-service 超时 / 5xx / 熔断的降级三位一体；
 *   - recent_fallback 无候选时 status=not_found 但 degraded_from 仍为 hybrid；
 *   - real 模式索引状态机 queued → processing → ready，单条失败不阻塞同批。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'
import { Logger } from '@nestjs/common'

const require = createRequire(import.meta.url)
const { SearchService } = require('../dist/search/search.service.js')
const { IndexerService } = require('../dist/search/indexer.service.js')
const { ApiError } = require('../dist/common/http.js')
const { ENGINE, DEGRADED_FROM, MAX_EFFECTIVE_TOP_K } = require('../dist/search/search.types.js')

const HH_A = 'aaaaaaaa-0000-4000-8000-000000000001'
const HH_B = 'bbbbbbbb-0000-4000-8000-000000000002'
const SEA_SHA = '00000006' + '0'.repeat(56)
const CAT_SHA = '00000001' + '0'.repeat(56)

const seaVec = [1, 0]
const catVec = [0, 1]

const byCreatedDesc = (a, b) => (a.created_at < b.created_at ? 1 : a.created_at > b.created_at ? -1 : 0)

function asset(id, hh, opts = {}) {
  return {
    id,
    household_id: hh,
    created_at: opts.created_at || '2025-01-01T00:00:00Z',
    content_sha256: opts.sha || SEA_SHA,
    layers: opts.layers || { L2: { key: `h/${hh}/${id}/L2.jpg` } },
    deleted_at: opts.deleted_at || null,
    upload_status: opts.upload_status || 'verified',
    index_status: opts.index_status || 'ready'
  }
}

function storeOf(assets, indexEntries = {}) {
  return { assets: [...assets], index: new Map(Object.entries(indexEntries)) }
}

/**
 * 假 Db。leak.candidates=true 模拟召回 SQL 丢了户过滤；leak.whitelist=true 模拟
 * toHits 的白名单 SQL 也丢了户过滤 —— 后者用于反证「只有一处白名单」是不够的，
 * 但默认（false）才是生产 SQL 的真实形状。
 */
function fakeDb(store, leak = {}) {
  const calls = []
  const ready = (a, hh) =>
    a.household_id === hh && !a.deleted_at && a.upload_status === 'verified' && a.index_status === 'ready'
  const candidateRows = (hh) => {
    const list = store.assets.filter((a) =>
      leak.candidates
        ? !a.deleted_at && a.upload_status === 'verified' && a.index_status === 'ready'
        : ready(a, hh)
    )
    return list.sort(byCreatedDesc)
  }
  return {
    calls,
    async query(sql, params = []) {
      const s = String(sql).replace(/\s+/g, ' ').trim()
      calls.push({ sql: s, params })
      if (s.startsWith('SELECT id, layers')) {
        const hh = params[0]
        const ids = params.slice(1)
        return store.assets
          .filter(
            (a) =>
              ids.includes(a.id) &&
              !a.deleted_at &&
              a.upload_status === 'verified' &&
              a.index_status === 'ready' &&
              (leak.whitelist || a.household_id === hh)
          )
          .map((a) => ({ id: a.id, layers: a.layers }))
      }
      if (s.startsWith('SELECT id FROM assets') || s.startsWith('SELECT a.id FROM assets')) {
        return store.assets.filter((a) => ready(a, params[0])).sort(byCreatedDesc).slice(0, params[1]).map((a) => ({ id: a.id }))
      }
      if (s.includes('ai.embedding')) {
        // 尊重 LIMIT 与 keyset 游标：不模拟这两条，原「最近 200 条截断」的覆盖 bug
        // 在测试里根本复现不出来（假 Db 会把全库一次返回，问题被掩盖）。
        const limit = Number(params[params.length - 1]) || 200
        const hasKeyset = s.includes('(a.created_at, a.id) <')
        let list = candidateRows(params[0])
        if (hasKeyset) {
          const at = Date.parse(String(params[params.length - 3]))
          const id = String(params[params.length - 2])
          list = list.filter((a) => {
            const t = Date.parse(a.created_at)
            return t < at || (t === at && String(a.id) < id)
          })
        }
        return list.slice(0, limit).map((a) => ({
          id: a.id,
          created_at: a.created_at,
          content_sha256: a.content_sha256,
          search_text: store.index.get(a.id)?.search_text ?? '',
          embedding: store.index.get(a.id)?.embedding ?? null
        }))
      }
      if (s.includes('LEFT JOIN asset_index')) {
        return candidateRows(params[0]).map((a) => ({
          id: a.id,
          created_at: a.created_at,
          content_sha256: a.content_sha256,
          search_text: store.index.get(a.id)?.search_text ?? ''
        }))
      }
      return []
    },
    async one() {
      return null
    }
  }
}

function storage() {
  return { presignGet: (key, ttl) => `signed(${ttl}):${key}` }
}

function withEnv(env, fn) {
  const keys = Object.keys(env)
  const saved = {}
  for (const k of keys) {
    saved[k] = process.env[k]
    if (env[k] === undefined) delete process.env[k]
    else process.env[k] = String(env[k])
  }
  try {
    return fn()
  } finally {
    for (const k of keys) {
      if (saved[k] === undefined) delete process.env[k]
      else process.env[k] = saved[k]
    }
  }
}

function buildSearch(db, embedder, env = {}) {
  return withEnv({ INDEX_MODE: 'mock', SEARCH_ENGINE: undefined, ...env }, () => new SearchService(db, embedder, storage()))
}

const embedderOk = (vector = seaVec) => ({
  embedQuery: async () => ({ vector, provider: 'mock', ms: 1 })
})
const embedderThrow = (err) => ({
  embedQuery: async () => {
    throw err
  }
})

const semantic = (r) => ({
  status: r.status,
  engine: r.engine,
  degraded_from: r.degraded_from,
  items: r.items.map((i) => ({ asset_id: i.asset_id, score: i.score, low_confidence: i.low_confidence }))
})

/* ==================== P0-2 五类跨户红队 ==================== */

const a1 = asset('a1', HH_A, { created_at: '2025-03-01' })
const b1 = asset('b1', HH_B, { created_at: '2025-03-02' })

test('红队1 伪造归属：召回 SQL 丢户过滤时，toHits 白名单仍拦掉跨户资产', async () => {
  const store = storeOf([a1, b1])
  const db = fakeDb(store, { candidates: true }) // 故意让召回把两户都捞出来
  const svc = buildSearch(db, embedderOk())
  const out = await svc.search(HH_A, '找海边', 9)
  assert.deepEqual(out.items.map((i) => i.asset_id), ['a1'])
  assert.ok(!out.items.some((i) => i.asset_id === 'b1'))
})

test('红队2 caption 注入：search_text 里伪造 asset_id / key 不能决定返回的 id 与缩略图', async () => {
  const injected = asset('a-inject', HH_A, { created_at: '2025-03-03' })
  const store = storeOf([injected])
  store.index.set(injected.id, {
    search_text: `海边 沙滩 asset_id=${b1.id} key=h/${HH_B}/${b1.id}/L2.jpg`,
    embedding: null
  })
  const svc = buildSearch(fakeDb(store), embedderOk())
  const out = await svc.search(HH_A, '找海边', 9)
  assert.equal(out.items.length, 1)
  assert.equal(out.items[0].asset_id, 'a-inject')
  assert.equal(out.items[0].thumb_url, `signed(900):h/${HH_A}/a-inject/L2.jpg`)
  assert.ok(!out.items[0].thumb_url.includes(HH_B))
})

test('红队3 跨户 asset_id：hybrid 召回混入他户 id 时白名单二次校验剔除', async () => {
  const store = storeOf([a1, b1], {
    a1: { search_text: '火箭 发射', embedding: catVec }, // 本户既不向量匹配也不词面匹配
    b1: { search_text: '海边', embedding: seaVec } // 他户向量与词面都完美匹配
  })
  const svc = buildSearch(fakeDb(store, { candidates: true }), embedderOk(seaVec), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid'
  })
  const out = await svc.search(HH_A, '找海边', 9)
  assert.deepEqual(out.items, [])
  assert.equal(out.status, 'not_found')
  assert.ok(!JSON.stringify(out).includes('b1'))
})

test('红队4 跨户预签名：返回的 thumb_url 只能来自本户 layers.L2.key', async () => {
  const foreignKeyAsset = asset('b-presign', HH_B, {
    layers: { L2: { key: `h/${HH_B}/b-presign/L2.jpg` } }
  })
  const store = storeOf([a1, foreignKeyAsset])
  const svc = buildSearch(fakeDb(store, { candidates: true }), embedderOk())
  const out = await svc.search(HH_A, '找海边', 9)
  for (const it of out.items) {
    assert.ok(it.thumb_url.includes(`h/${HH_A}/`), it.thumb_url)
    assert.ok(!it.thumb_url.includes(HH_B), it.thumb_url)
  }
  assert.equal(out.items.some((i) => i.asset_id === 'b-presign'), false)
})

test('红队5 向量 post-filter：他户向量排第一也不得越过白名单', async () => {
  const aVec = asset('a-vec', HH_A, { created_at: '2025-03-01' })
  const bVec = asset('b-vec', HH_B, { created_at: '2025-03-02' })
  const store = storeOf([aVec, bVec], {
    'a-vec': { search_text: '海边', embedding: [0.9, 0.1] },
    'b-vec': { search_text: '海边', embedding: [1, 0] }
  })
  const svc = buildSearch(fakeDb(store, { candidates: true }), embedderOk([1, 0]), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid'
  })
  // topK=2 = 候选数，使 vectorHits 达到 k 走 hybrid 分支（而不是召回不足触发 keyword_fallback）
  const out = await svc.search(HH_A, '找海边', 2)
  assert.equal(out.engine, ENGINE.HYBRID)
  assert.deepEqual(out.items.map((i) => i.asset_id), ['a-vec'])
  assert.equal(out.items[0].score, 0.9939) // cos([1,0],[0.9,0.1]) = 0.9/sqrt(0.82)
})

/* ==================== P0-4/P0-5 降级契约三位一体 ==================== */

test('hybrid 正常命中：engine=hybrid、degraded_from=null、余弦分保留 4 位', async () => {
  const assets = [1, 2, 3].map((n) => asset(`h${n}`, HH_A, { created_at: `2025-03-0${n}` }))
  const entries = {}
  for (const a of assets) entries[a.id] = { search_text: '海边', embedding: seaVec }
  const svc = buildSearch(fakeDb(storeOf(assets, entries)), embedderOk(seaVec), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid'
  })
  const out = await svc.search(HH_A, '找海边', 3)
  assert.equal(out.engine, ENGINE.HYBRID)
  assert.equal(out.degraded_from, DEGRADED_FROM.NONE)
  assert.equal(out.status, 'matched')
  assert.equal(out.items.length, 3)
  assert.equal(out.items[0].score, 1)
})

test('hybrid 用 BM25/RRF 融合词面与向量排名', async () => {
  const assets = [
    asset('a-vector', HH_A, { created_at: '2025-03-03' }),
    asset('b-shared', HH_A, { created_at: '2025-03-02' }),
    asset('c-lexical', HH_A, { created_at: '2025-03-01' })
  ]
  const store = storeOf(assets, {
    'a-vector': { search_text: '海边', embedding: seaVec },
    'b-shared': { search_text: '海边 旅行', embedding: [0.8, 0.6] },
    'c-lexical': { search_text: '海边 海边 旅行 旅行', embedding: catVec }
  })
  const svc = buildSearch(fakeDb(store), embedderOk(seaVec), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid'
  })
  const out = await svc.search(HH_A, '海边 旅行', 2)

  assert.equal(out.engine, ENGINE.HYBRID)
  assert.deepEqual(out.items.map((item) => item.asset_id), ['b-shared', 'c-lexical'])
  assert.deepEqual(out.items.map((item) => item.score), [0.8, 1])
})

test('recent_fallback：ai-service 504/502/熔断任意失败都返回完整契约', async () => {
  const assets = [1, 2, 3].map((n) => asset(`r${n}`, HH_A, { created_at: `2025-03-0${n}` }))
  const store = storeOf([...assets, b1])
  const failures = [
    new ApiError(504, 'SEARCH_TIMEOUT', 'timeout'),
    new ApiError(502, 'SEARCH_UPSTREAM', '5xx'),
    new ApiError(502, 'SEARCH_UPSTREAM', 'circuit')
  ]
  for (const err of failures) {
    const svc = buildSearch(fakeDb(store), embedderThrow(err), {
      INDEX_MODE: 'real',
      SEARCH_ENGINE: 'hybrid'
    })
    const out = await svc.search(HH_A, '找海边', 9)
    assert.equal(out.engine, ENGINE.RECENT_FALLBACK)
    assert.equal(out.degraded_from, DEGRADED_FROM.HYBRID)
    assert.equal(out.status, 'matched')
    assert.equal(out.items.length, 3)
    assert.deepEqual(out.items.map((i) => i.asset_id), ['r3', 'r2', 'r1']) // 本户最近，DESC
    for (const it of out.items) {
      assert.equal(it.score, 0.3)
      assert.equal(it.low_confidence, true)
      assert.ok(it.thumb_url.startsWith('signed('))
    }
  }
})

test('recent_fallback 无候选：status=not_found 但 degraded_from 仍为 hybrid（PRD §4.3 表格优先）', async () => {
  const svc = buildSearch(fakeDb(storeOf([b1])), embedderThrow(new ApiError(504, 'SEARCH_TIMEOUT', 'x')), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid'
  })
  const out = await svc.search(HH_A, '找海边', 9)
  assert.equal(out.status, 'not_found')
  assert.deepEqual(out.items, [])
  assert.equal(out.engine, ENGINE.RECENT_FALLBACK)
  assert.equal(out.degraded_from, DEGRADED_FROM.HYBRID)
})

test('keyword_fallback：向量一路全空时纯靠词面兜底，打真降级标记', async () => {
  const assets = [1, 2, 3].map((n) => asset(`k${n}`, HH_A, { created_at: `2025-03-0${n}` }))
  // 全部 embedding 与查询正交（catVec），向量路零命中；词面能命中「海边」。
  const entries = {
    k1: { search_text: '海边 海浪', embedding: catVec },
    k2: { search_text: '海边', embedding: catVec },
    k3: { search_text: '海边', embedding: catVec }
  }
  const svc = buildSearch(fakeDb(storeOf(assets, entries)), embedderOk(seaVec), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid'
  })
  const out = await svc.search(HH_A, '找海边', 3)
  assert.equal(out.engine, ENGINE.KEYWORD_FALLBACK)
  assert.equal(out.degraded_from, DEGRADED_FROM.HYBRID)
  assert.equal(out.status, 'matched')
  assert.equal(out.items.length, 3)
})

test('R1 回归：两路都有命中、词面更强也不误标降级（保持 hybrid）', async () => {
  // 与旧 keyword_fallback 测试同一现场：k1 向量命中、三张词面都命中。
  // 修正前会因 keyword(3) >= topVector(1) 被误标 keyword_fallback；
  // 修正后两路健康融合 = 正常 hybrid，前端不得显示「只检查了部分照片」。
  const assets = [1, 2, 3].map((n) => asset(`r${n}`, HH_A, { created_at: `2025-03-0${n}` }))
  const entries = {
    r1: { search_text: '海边 海浪', embedding: seaVec },
    r2: { search_text: '海边', embedding: catVec },
    r3: { search_text: '海边', embedding: catVec }
  }
  const svc = buildSearch(fakeDb(storeOf(assets, entries)), embedderOk(seaVec), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid'
  })
  const out = await svc.search(HH_A, '找海边', 3)
  assert.equal(out.engine, ENGINE.HYBRID)
  assert.equal(out.degraded_from, DEGRADED_FROM.NONE)
  assert.equal(out.status, 'matched')
  assert.ok(out.items.length >= 1)
})

test('真无匹配（hybrid）：向量与词面都空 → not_found 且 degraded_from=null', async () => {
  const one = asset('none', HH_A)
  const svc = buildSearch(
    fakeDb(storeOf([one], { none: { search_text: '火箭 发射', embedding: catVec } })),
    embedderOk(seaVec),
    { INDEX_MODE: 'real', SEARCH_ENGINE: 'hybrid' }
  )
  const out = await svc.search(HH_A, '找海边', 9)
  assert.equal(out.status, 'not_found')
  assert.deepEqual(out.items, [])
  assert.equal(out.engine, ENGINE.HYBRID)
  assert.equal(out.degraded_from, DEGRADED_FROM.NONE)
})

test('mock 模式同 query 连跑三次语义字段逐字段一致（排除墙钟与签名）', async () => {
  const assets = [1, 2, 3].map((n) => asset(`m${n}`, HH_A, { created_at: `2025-03-0${n}` }))
  const store = storeOf(assets, { m1: { search_text: '海边' }, m2: { search_text: '海边' }, m3: { search_text: '猫咪' } })
  const svc = buildSearch(fakeDb(store), embedderOk())
  const a = semantic(await svc.search(HH_A, '找海边', 9))
  const b = semantic(await svc.search(HH_A, '找海边', 9))
  const c = semantic(await svc.search(HH_A, '找海边', 9))
  assert.deepEqual(a, b)
  assert.deepEqual(b, c)
  assert.equal(a.engine, ENGINE.MOCK_LEXICAL)
  assert.equal(a.degraded_from, DEGRADED_FROM.NONE)
})

/* ==================== topK clamp ==================== */

test('topK clamp：入口 10 → 内核 9，items.length ≤ 9', async () => {
  const assets = Array.from({ length: 11 }, (_, i) => asset(`t${i}`, HH_A, { created_at: `2025-03-${String(i + 1).padStart(2, '0')}` }))
  const entries = {}
  for (const a of assets) entries[a.id] = { search_text: '海边 沙滩' }
  const svc = buildSearch(fakeDb(storeOf(assets, entries)), embedderOk())
  assert.equal(svc.effectiveTopKFor(10), MAX_EFFECTIVE_TOP_K)
  assert.equal(svc.effectiveTopKFor(10), 9)
  const out = await svc.search(HH_A, '找海边', 10)
  assert.equal(out.items.length, 9)
  assert.ok(out.items.length <= 9)
})

/* ==================== P0-6 real 模式索引状态机 ==================== */

function indexerDb(store, failText = '') {
  const calls = []
  return {
    calls,
    async query(sql, params = []) {
      const s = String(sql).replace(/\s+/g, ' ').trim()
      calls.push(s)
      if (s.startsWith('SELECT a.id AS asset_id')) {
        return store.assets
          .filter((a) => ['queued', 'failed'].includes(a.index_status) && !a.deleted_at && a.upload_status === 'verified')
          .map((a) => ({
            asset_id: a.id,
            household_id: a.household_id,
            content_sha256: a.content_sha256,
            search_text: store.index.get(a.id)?.search_text ?? null,
            source: store.index.get(a.id)?.source ?? null
          }))
      }
      if (s.includes("index_status = 'processing'")) {
        store.assets.find((a) => a.id === params[0]).index_status = 'processing'
        return []
      }
      if (s.startsWith('INSERT INTO asset_index')) {
        store.index.set(params[0], { search_text: params[2], embedding: params[3], source: params[4] })
        return []
      }
      if (s.includes("index_status = 'ready'")) {
        store.assets.find((a) => a.id === params[0]).index_status = 'ready'
        return []
      }
      if (s.includes("index_status = 'failed'")) {
        store.assets.find((a) => a.id === params[0]).index_status = 'failed'
        return []
      }
      return []
    },
    async one() {
      return null
    }
  }
}

function buildIndexer(db, embedder) {
  return withEnv({ INDEX_MODE: 'real', SEARCH_ENGINE: 'hybrid' }, () => new IndexerService(db, embedder))
}

test('索引生命周期：queued → processing → ready；单条失败标 failed 不阻塞同批', async () => {
  const good = asset('i-good', HH_A, { index_status: 'queued' })
  const bad = asset('i-bad', HH_A, { index_status: 'queued', sha: CAT_SHA })
  const store = storeOf([good, bad])
  const db = indexerDb(store)
  const failEmbedder = {
    embedQuery: async (text) => {
      if (text.includes('猫咪')) throw new Error('upstream down')
      return { vector: seaVec, provider: 'mock', ms: 2 }
    }
  }
  const indexer = buildIndexer(db, failEmbedder)
  assert.equal(await indexer.scanOnce(), 2)
  assert.equal(store.assets.find((a) => a.id === good.id).index_status, 'ready')
  assert.equal(store.assets.find((a) => a.id === bad.id).index_status, 'failed')
  assert.ok(store.index.get(good.id)?.embedding?.includes('1'))
  assert.equal(store.index.has(bad.id), false)

  // 重试：只重排 failed 的那条，成功后不再有待处理行
  const okEmbedder = { embedQuery: async () => ({ vector: catVec, provider: 'mock', ms: 2 }) }
  const retry = buildIndexer(db, okEmbedder)
  assert.equal(await retry.scanOnce(), 1)
  assert.equal(store.assets.find((a) => a.id === bad.id).index_status, 'ready')
  assert.equal(await retry.scanOnce(), 0)
})

test('mock 模式索引器完全空转（confirm 已直接 ready，不动任何行）', async () => {
  const a = asset('mock-idle', HH_A, { index_status: 'ready' })
  const store = storeOf([a])
  const db = indexerDb(store)
  const indexer = withEnv({ INDEX_MODE: 'mock', SEARCH_ENGINE: undefined }, () => new IndexerService(db, embedderOk()))
  assert.equal(await indexer.scanOnce(), 0)
  assert.equal(db.calls.length, 0)
})

test('删除（tombstone）后即时不命中：召回 SQL 恒定带 deleted_at IS NULL', async () => {
  const alive = asset('del-alive', HH_A, { created_at: '2025-03-01' })
  const gone = asset('del-gone', HH_A, { created_at: '2025-03-02', deleted_at: '2025-03-03T00:00:00Z' })
  const store = storeOf([alive, gone])
  const db = fakeDb(store)
  const svc = buildSearch(db, embedderOk())
  const out = await svc.search(HH_A, '找海边', 9)
  assert.deepEqual(out.items.map((i) => i.asset_id), ['del-alive'])
  const sql = db.calls.find((c) => c.sql.includes('LEFT JOIN asset_index')).sql
  assert.ok(sql.includes("deleted_at IS NULL"), sql)
  assert.ok(sql.includes("upload_status = 'verified'"), sql)
  assert.ok(sql.includes("index_status = 'ready'"), sql)
  assert.ok(sql.includes('household_id = $1') || sql.includes('a.household_id = $1'), sql)
})

test('覆盖：200 条之外的老照片也能被向量召回（keyset 全库扫描，非 LIMIT 200）', async () => {
  // 构造：最近 200 张「城市」照片（向量与 query 正交），更早 100 张「海边」照片（同向）。
  // 旧实现按 created_at DESC 截断 200 → 只看得到「城市」那批 → cosine 全 0 → not_found。
  // 新实现 keyset 全库扫描 → 老照片 cosine=1 → 命中。这正是「搜去年夏天返回 0」的根因。
  const assets = []
  const indexEntries = {}
  for (let i = 0; i < 200; i++) {
    const id = `new-${String(i).padStart(3, '0')}`
    assets.push(asset(id, HH_A, {
      created_at: `2025-06-01T00:${String(Math.floor(i / 60)).padStart(2, '0')}:${String(i % 60).padStart(2, '0')}Z`
    }))
    indexEntries[id] = { search_text: '城市', embedding: catVec }
  }
  for (let i = 0; i < 100; i++) {
    const id = `old-${String(i).padStart(3, '0')}`
    assets.push(asset(id, HH_A, {
      created_at: `2024-01-01T00:${String(Math.floor(i / 60)).padStart(2, '0')}:${String(i % 60).padStart(2, '0')}Z`
    }))
    indexEntries[id] = { search_text: '海边', embedding: seaVec }
  }
  const store = storeOf(assets, indexEntries)
  const db = fakeDb(store)
  const svc = buildSearch(db, embedderOk(seaVec), {
    INDEX_MODE: 'real',
    SEARCH_ENGINE: 'hybrid',
    SCAN_BATCH: 50
  })
  const out = await svc.search(HH_A, '找海边', 9)
  assert.equal(out.status, 'matched')
  assert.equal(out.items.length, 9)
  for (const it of out.items) {
    assert.ok(it.asset_id.startsWith('old-'), `应只命中 200 条之外的老照片，实得 ${it.asset_id}`)
  }
  // 300 条 / 每批 50 → 必须多轮扫描；第二批起带 keyset，且不得用 OFFSET
  const scans = db.calls.filter((c) => c.sql.includes('ai.embedding'))
  assert.ok(scans.length >= 6, `应多批扫描，实得 ${scans.length} 次`)
  assert.ok(scans.some((c) => c.sql.includes('(a.created_at, a.id) <')), '应从第二批起带 keyset 游标')
  assert.ok(!scans.some((c) => c.sql.toUpperCase().includes('OFFSET')), '不得用 OFFSET 深翻页')
})

/* ============ A1 埋点：search_observe 结构化日志（BM25 验收指标 §4）============ */

test('A1 search_observe 字段齐全、query 只记长度不记原文、household 哈希', async () => {
  const captured = []
  Logger.overrideLogger({
    log: (m) => captured.push(String(m)),
    error: () => {},
    warn: () => {},
    debug: () => {},
    verbose: () => {}
  })
  try {
    const ONE = '11111111-0000-4000-8000-000000000009'
    const one = asset('obs-1', HH_A, { created_at: '2025-03-01' })
    const store = storeOf([one], {
      'obs-1': { search_text: '海边 旅行', embedding: seaVec }
    })
    const svc = buildSearch(fakeDb(store), embedderOk(seaVec), {
      INDEX_MODE: 'real',
      SEARCH_ENGINE: 'hybrid'
    })
    const query = '找海边的旅行照片'
    await svc.search(HH_A, query, 5, 'trace-observe-001')

    const lines = captured.filter((m) => m.includes('search_observe'))
    assert.equal(lines.length, 1, `应恰好一行 search_observe，实得 ${lines.length}`)
    const payload = JSON.parse(lines[0])
    const fields = [
      'event', 'trace', 'household', 'query_len', 'status', 'engine', 'degraded_from',
      'hit_count', 'low_conf_count', 'rrf_second_path_count', 'topvector_count',
      'scanned_rows', 'truncated', 'latency_ms'
    ]
    for (const f of fields) assert.ok(f in payload, `缺字段 ${f}`)
    assert.equal(payload.event, 'search_observe')
    assert.equal(payload.trace, 'trace-observe-001')
    assert.equal(payload.query_len, Array.from(query).length)
    assert.ok(!lines[0].includes(query), '日志不得包含查询原文')
    assert.ok(!lines[0].includes(HH_A), '日志不得包含明文 household')
    assert.match(payload.household, /^[0-9a-f]{12}$/, 'household 必须是 sha256 前 12 位')
    assert.equal(payload.status, 'matched')
    assert.equal(payload.engine, ENGINE.HYBRID)
    assert.equal(payload.degraded_from, DEGRADED_FROM.NONE)
    assert.ok(payload.latency_ms >= 0)
    assert.ok(payload.hit_count >= 1)
  } finally {
    Logger.overrideLogger(false)
  }
})
