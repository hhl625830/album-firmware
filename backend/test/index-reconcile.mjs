/**
 * index-reconcile.mjs — INDEX_MODE 切档不丢库的验收
 *
 * 场景：`INDEX_MODE=mock` 时 confirm 直接把资产置 `ready`（那时只需词面检索，没有向量），
 * 而 indexer 只扫 `queued`/`failed`。切到 `real` 后，这批资产既不会被扫到、也没有向量，
 * 向量检索与词面兜底都看不见它们 —— 用户看到「照片还在，但搜什么都说没找到」，且无任何报错。
 *
 * 这里用内存库把四种行形态各建一条，断言 reconcile() 只把「该重排的」重排。
 */
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'

const require = createRequire(import.meta.url)
const { PGlite } = require('@electric-sql/pglite')

const DIM = 512
/** 让 resolveSearchConfig() 在 IndexerService 构造时走 real + hybrid */
process.env.INDEX_MODE = 'real'
process.env.SEARCH_ENGINE = 'hybrid'
process.env.EMBED_DIM = String(DIM)

const { IndexerService } = require('../dist/search/indexer.service.js')

/** Db 只被用到 query()；用 pglite 直接兜住，避免拉起整个 Nest */
class LiteDb {
  constructor(lite) {
    this.lite = lite
  }
  async query(sql, params = []) {
    const res = await this.lite.query(sql, params)
    return res.rows
  }
}

const HH = '11111111-1111-4111-8111-111111111111'
const vec = (dim, v = 0.5) => `{${new Array(dim).fill(v).join(',')}}`

test('切到 real 后，ready 但缺向量/向量维度过期的资产被重新入队', async () => {
  const lite = new PGlite('memory://')
  await lite.waitReady
  await lite.exec(`
    CREATE TABLE assets (
      id text PRIMARY KEY,
      household_id text NOT NULL,
      content_sha256 text,
      upload_status text NOT NULL DEFAULT 'verified',
      index_status text NOT NULL DEFAULT 'queued',
      deleted_at timestamptz
    );
    CREATE TABLE asset_index (
      asset_id text PRIMARY KEY,
      household_id text NOT NULL,
      search_text text,
      embedding double precision[],
      source text,
      index_version text,
      model text,
      updated_at timestamptz DEFAULT now()
    );
  `)
  const asset = (id, status = 'ready') =>
    lite.query(`INSERT INTO assets (id, household_id, index_status) VALUES ($1,$2,$3)`, [id, HH, status])
  const indexRow = (id, text, emb) =>
    lite.query(
      `INSERT INTO asset_index (asset_id, household_id, search_text, embedding, index_version)
       VALUES ($1,$2,$3,$4::double precision[],'v1')`,
      [id, HH, text, emb]
    )

  await asset('a-null-vector') // 有标签、无向量 → 必须重排
  await indexRow('a-null-vector', '海边 沙滩', null)

  await asset('a-good') // 有标签、向量正常 → 不动
  await indexRow('a-good', '猫咪 沙发', vec(DIM))

  await asset('a-stale-dim') // 有标签、维度过期（换过 embedding 模型）→ 重排
  await indexRow('a-stale-dim', '火箭 发射', vec(3))

  await asset('a-no-index') // 压根没有索引行（也就没有标签）→ 不动，否则每轮重试失败
  await asset('a-empty-text') // 有索引行但没有文本 → 不动
  await indexRow('a-empty-text', '', null)

  const svc = new IndexerService(new LiteDb(lite), { embedQuery: async () => ({ vector: [] }) })
  const requeued = await svc.reconcile()
  assert.equal(requeued, 2, '只应重排 a-null-vector 与 a-stale-dim')

  const rows = await lite.query(`SELECT id, index_status FROM assets ORDER BY id`)
  const state = Object.fromEntries(rows.rows.map((r) => [r.id, r.index_status]))
  assert.deepEqual(state, {
    'a-good': 'ready',
    'a-null-vector': 'queued',
    'a-stale-dim': 'queued',
    'a-no-index': 'ready',
    'a-empty-text': 'ready'
  })

  // 幂等：再跑一次不应产生新的改动（对账每 60 轮扫一次，必须便宜且稳定）
  assert.equal(await svc.reconcile(), 0, '第二次对账应为 0（已重排的行不再是 ready）')

  await lite.close()
})

test('mock 档下 reconcile 完全空转（不能把只做词面检索引的资产排进向量队列）', async () => {
  process.env.INDEX_MODE = 'mock'
  process.env.SEARCH_ENGINE = 'mock-lexical'
  const lite = new PGlite('memory://')
  await lite.waitReady
  await lite.exec(`
    CREATE TABLE assets (id text PRIMARY KEY, household_id text, content_sha256 text,
      upload_status text DEFAULT 'verified', index_status text DEFAULT 'ready', deleted_at timestamptz);
    CREATE TABLE asset_index (asset_id text PRIMARY KEY, household_id text, search_text text,
      embedding double precision[], source text, index_version text, model text, updated_at timestamptz);
  `)
  await lite.query(`INSERT INTO assets (id, household_id) VALUES ('x', $1)`, [HH])
  await lite.query(
    `INSERT INTO asset_index (asset_id, household_id, search_text, index_version) VALUES ('x',$1,'海边','v1')`,
    [HH]
  )

  const svc = new IndexerService(new LiteDb(lite), { embedQuery: async () => ({ vector: [] }) })
  assert.equal(await svc.reconcile(), 0)
  assert.equal(await svc.scanOnce(), 0, 'mock 档 scanOnce 也必须空转')

  await lite.close()
  process.env.INDEX_MODE = 'real'
  process.env.SEARCH_ENGINE = 'hybrid'
})
