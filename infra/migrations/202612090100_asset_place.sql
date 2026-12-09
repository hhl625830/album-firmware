-- V1.6：照片粗地名。只前滚、可重复执行。
-- 只存城市/区县/地标文本，**不存经纬度**；来源只允许 EXIF 逆地理。
ALTER TABLE assets ADD COLUMN IF NOT EXISTS place_name     text NOT NULL DEFAULT '';
ALTER TABLE assets ADD COLUMN IF NOT EXISTS place_city     text NOT NULL DEFAULT '';
ALTER TABLE assets ADD COLUMN IF NOT EXISTS place_district text NOT NULL DEFAULT '';
ALTER TABLE assets ADD COLUMN IF NOT EXISTS place_source   text NOT NULL DEFAULT '';

-- 约束用 DO 块，兼容已有表重复执行
DO $$
BEGIN
  IF NOT EXISTS (
    SELECT 1 FROM pg_constraint WHERE conname = 'assets_place_source_check'
  ) THEN
    ALTER TABLE assets
      ADD CONSTRAINT assets_place_source_check
      CHECK (place_source IN ('', 'exif'));
  END IF;
END $$;

CREATE INDEX IF NOT EXISTS assets_household_place_idx
  ON assets (household_id, place_city, place_name);
