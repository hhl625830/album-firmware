-- V1.8：拍摄日口径。captured_at 是 UTC 绝对时刻（既有），
-- captured_at_offset_min 是"解释它所用的本地偏移"，两者合起来才能得到拍摄地本地日。
-- NULL = 老数据，规则按 UTC 判日（与 V1.7 逐字节一致，不改变既有可见行为）。
-- 只前滚、可重复执行（IF NOT EXISTS + DO $$ 守卫）。
ALTER TABLE assets ADD COLUMN IF NOT EXISTS captured_at_offset_min smallint;

DO $$
BEGIN
  IF NOT EXISTS (SELECT 1 FROM pg_constraint WHERE conname = 'assets_capture_offset_range') THEN
    ALTER TABLE assets
      ADD CONSTRAINT assets_capture_offset_range
      CHECK (captured_at_offset_min IS NULL OR captured_at_offset_min BETWEEN -840 AND 840);
  END IF;
END $$;
