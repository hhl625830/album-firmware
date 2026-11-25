-- A02 资产语义列。只前滚、全 IF NOT EXISTS，可重复执行。
-- captured_at = 拍摄时间（对外 capture_time）；created_at = 上传时间（对外 upload_time）。
-- 二者已经严格分离：本迁移**不**改名、**不**新增 upload_time 列。
-- capture_time 缺失一律返回 NULL，禁止用 created_at 兜底（架构 §4.1 硬约束 4）。
ALTER TABLE assets ADD COLUMN IF NOT EXISTS favorite        boolean NOT NULL DEFAULT false;
ALTER TABLE assets ADD COLUMN IF NOT EXISTS media_type      text; -- 'image/jpeg' | 'image/png' | 'image/heic'
ALTER TABLE assets ADD COLUMN IF NOT EXISTS perceptual_hash text; -- 64bit dHash hex（16 位），可空，存量不补算

-- 部分索引：只覆盖未删除且算过感知哈希的资产；跨户过滤由 household_id 打头。
CREATE INDEX IF NOT EXISTS assets_household_phash_idx
  ON assets (household_id, perceptual_hash)
  WHERE deleted_at IS NULL AND perceptual_hash IS NOT NULL;
