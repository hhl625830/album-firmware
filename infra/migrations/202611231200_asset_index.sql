-- 语义检索索引表。只前滚、全 IF NOT EXISTS（infra/migrations 唯一纪律）。
-- embedding 用 float8[] 而非 pgvector：pglite e2e 无扩展；余弦在后端 JS 内计算。
CREATE TABLE IF NOT EXISTS asset_index (
  asset_id      uuid PRIMARY KEY REFERENCES assets(id) ON DELETE CASCADE,
  household_id  uuid NOT NULL REFERENCES households(id),
  -- caption + tags 拼接文本；mock 词面匹配输入；种子注入或固定词表兜底
  search_text   text NOT NULL DEFAULT '',
  -- 512 维向量，mock 模式为 NULL；index_version 变更时由 indexer 重写
  embedding     double precision[],
  index_version text NOT NULL DEFAULT 'v1',
  -- seed | demo-vocab | pipeline：标注来源，评测可信度判据
  source        text NOT NULL DEFAULT 'demo-vocab',
  model         text,
  created_at    timestamptz NOT NULL DEFAULT now(),
  updated_at    timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS asset_index_household_idx ON asset_index (household_id);
