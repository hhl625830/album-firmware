-- V1.8：地点索引是家庭级隐私授权，唯一真源在 households。
-- DEFAULT true 与 V1.6 现状（本机默认开启）一致，不是新阈值；不改变任何既有行的行为。
-- 只前滚、可重复执行（全部 IF NOT EXISTS）。
--
-- ⚠️ 本文件里的 4 个 place_index_* 列在 V1.7 Batch A 的代码里**零引用**，
--    但它们**不是死列**：架构已裁定 P0-3（T28，Batch B）"用 households 既有列、
--    不建 place_index_scopes 表"，这四列就是 T28 的既定地基（含后续的 place_index_epoch）。
--    清理"看起来没人用"的列时请先读 docs/architecture/V1.7-*§3.1，不要按引用数删库。
ALTER TABLE households ADD COLUMN IF NOT EXISTS place_index_enabled     boolean NOT NULL DEFAULT true;
ALTER TABLE households ADD COLUMN IF NOT EXISTS place_index_updated_at  timestamptz;
-- 存 user_id 便于审计"谁关的"；不加外键（members 是独立表，避免迁移顺序耦合）
ALTER TABLE households ADD COLUMN IF NOT EXISTS place_index_updated_by  uuid;

-- 清理审计：只记录最近一次全量清理的时间，用于 e2e 与运维判定"清过没有"
ALTER TABLE households ADD COLUMN IF NOT EXISTS place_index_cleared_at  timestamptz;
