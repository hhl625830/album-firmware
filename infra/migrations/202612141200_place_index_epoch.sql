-- 202612141200_place_index_epoch.sql
-- V1.7 P0-3（T28）：地点索引的清空水位（epoch）。只前滚、可重复执行。
--
-- 背景：`202612121000_household_place_privacy.sql` 已经合并入库（4 个 place_index_*
-- 列），按纪律**不许改已合并文件**，所以增量另起一份、时间戳排在它之后。
--
-- epoch 是"清空水位"，只在**关闭**时 +1，开启不前移：
--   - 默认 0 ⇒ 存量资产 place_epoch=0 = 当前 epoch 0 ⇒ 不会被误清（兼容性基石）；
--   - 关→开之后，关闭期间发的在途 ticket 带着旧 client_epoch 到达时，
--     写入闸比较 client_epoch 与当前 epoch 即可丢弃，避免"旧地名复活"（R-8）。
--
-- 为什么 `NOT NULL DEFAULT 0` 不能省：若允许 NULL，`place_epoch < epoch` 求值为 NULL
-- 会让对账闸把该清的资产判成"不用清"，这正是 R-8 的触发条件。

ALTER TABLE households ADD COLUMN IF NOT EXISTS place_index_epoch bigint NOT NULL DEFAULT 0;
ALTER TABLE assets ADD COLUMN IF NOT EXISTS place_epoch bigint NOT NULL DEFAULT 0;

-- 读闸/写入闸都会按 (household_id, place_epoch) 过滤大批量资产
CREATE INDEX IF NOT EXISTS assets_place_epoch_idx ON assets (household_id, place_epoch);
