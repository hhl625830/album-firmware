-- A03/A04 模板开关与设备偏好。只前滚、全 IF NOT EXISTS，可重复执行。
CREATE TABLE IF NOT EXISTS album_prefs (
  household_id  uuid NOT NULL REFERENCES households(id),
  template_id   text NOT NULL,
  enabled       boolean NOT NULL DEFAULT true,
  main_asset_id uuid,
  updated_at    timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (household_id, template_id)
);

-- 这是本次唯一加物理 RLS 的新表；既有 9 张表一律不补，仍走显式 household_id 过滤。
ALTER TABLE album_prefs ENABLE ROW LEVEL SECURITY;
ALTER TABLE album_prefs FORCE  ROW LEVEL SECURITY;

-- CREATE POLICY 没有 IF NOT EXISTS 语法，用 DO 块做存在性守卫，保证迁移可重放。
DO $$
BEGIN
  IF NOT EXISTS (
    SELECT 1 FROM pg_policies
     WHERE schemaname = 'public' AND tablename = 'album_prefs' AND policyname = 'album_prefs_tenant'
  ) THEN
    CREATE POLICY album_prefs_tenant ON album_prefs
      USING       (household_id = current_setting('app.household_id', true)::uuid)
      WITH CHECK  (household_id = current_setting('app.household_id', true)::uuid);
  END IF;
END
$$;

-- 设备侧偏好（如免打扰 / 夜间策略）的 JSON 容器；服务端按 household_id 归属读写。
ALTER TABLE devices ADD COLUMN IF NOT EXISTS prefs jsonb NOT NULL DEFAULT '{}'::jsonb;
