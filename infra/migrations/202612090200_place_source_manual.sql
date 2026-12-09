-- V1.6 iOS 兜底：iOS 微信 chooseMedia 会清掉 EXIF，允许用户批量补录地名。
-- exif = 自动逆地理；manual = 用户手动补录。仍然禁止任何坐标。
ALTER TABLE assets DROP CONSTRAINT IF EXISTS assets_place_source_check;
ALTER TABLE assets
  ADD CONSTRAINT assets_place_source_check
  CHECK (place_source IN ('', 'exif', 'manual'));
