-- 202611260100_label_jobs.sql — VLM 自动打标任务表 + 标签作者列（只前滚、全 IF NOT EXISTS）
--
-- 分工（设计 §0.1，唯一真相）：
--   asset_index.source       写入通道：seed | demo-vocab | pipeline（**不加 vlm 枚举**）
--   asset_index.label_source 文字作者：auto | vlm | user | manual（覆盖判定只看这一列）
-- 其中 user / manual 是锁定态，任何机器回写都不得覆盖。
ALTER TABLE asset_index ADD COLUMN IF NOT EXISTS label_source text NOT NULL DEFAULT 'auto';

-- 存量保守锁定：可能是人写的 pipeline / seed 文字一律先锁住，绝不开放给机器覆盖；
-- 其余（demo-vocab 等机器兜底）保持默认 auto。
UPDATE asset_index SET label_source = 'manual'
 WHERE label_source = 'auto' AND source IN ('pipeline', 'seed');

-- 任务表：事务性发件箱的轻量形态（入队与 confirm 同事务）。
-- id 用应用层 randomUUID() 生成，规避 pg / pglite 的 uuid() 方言差异。
CREATE TABLE IF NOT EXISTS label_jobs (
  id              text PRIMARY KEY,
  asset_id        uuid NOT NULL REFERENCES assets(id) ON DELETE CASCADE,
  household_id    uuid NOT NULL REFERENCES households(id),
  status          text NOT NULL DEFAULT 'queued',  -- queued|processing|succeeded|failed
  attempts        integer NOT NULL DEFAULT 0,
  max_attempts    integer NOT NULL DEFAULT 3,
  next_run_at     timestamptz NOT NULL DEFAULT now(),
  last_error_code text,                      -- 只存枚举码，绝不存 exception message / caption / tags
  skipped_reason  text,                      -- user_label | empty_label
  created_at      timestamptz NOT NULL DEFAULT now(),
  updated_at      timestamptz NOT NULL DEFAULT now()
);
CREATE UNIQUE INDEX IF NOT EXISTS label_jobs_asset_uniq ON label_jobs (asset_id);
CREATE INDEX IF NOT EXISTS label_jobs_claim_idx ON label_jobs (status, next_run_at);
CREATE INDEX IF NOT EXISTS label_jobs_household_idx ON label_jobs (household_id);
