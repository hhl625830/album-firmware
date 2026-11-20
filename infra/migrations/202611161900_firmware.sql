-- 202611161900_firmware.sql
-- 固件发布表：清单下发（GET /v1/ota/manifest）的唯一数据源
--
-- 三个字段的语义差别必须一次说清，否则「发布了但没人升」会查很久：
--   published_at  NULL = 草稿：对象已上传但还没放出去，设备看不到
--   yanked_at     NOT NULL = 撤回：曾经放出去过，现在不再下发（记录保留，因为
--                 已经有设备升上去了，删掉就查不到「这台机器装的哪个包」）
--   rollout_pct   灰度比例，100 = 全量。**默认 100** —— 默认 0 的话，
--                 发布者以为发成功了，实际一台设备都拿不到。

CREATE TABLE IF NOT EXISTS firmware_releases (
  id           uuid PRIMARY KEY,
  -- 与固件 esp_app_desc_t 里的版本串算出来的整数对齐，是唯一的大小判据
  version_code integer NOT NULL,
  version      text NOT NULL,
  object_key   text NOT NULL,
  size         bigint NOT NULL,
  sha256       text NOT NULL,
  notes        text,
  rollout_pct  integer NOT NULL DEFAULT 100,
  published_at timestamptz,
  yanked_at    timestamptz,
  created_at   timestamptz NOT NULL DEFAULT now(),
  CONSTRAINT firmware_rollout_range CHECK (rollout_pct BETWEEN 0 AND 100)
);

-- 同一 version_code 只允许存在一条未撤回的发布。
-- 允许两行同码时「下发哪一份」取决于 ORDER BY 的偶然顺序：
-- 两个包 sha256 不同、设备装完报的版本号一样，出问题无从对齐。
CREATE UNIQUE INDEX IF NOT EXISTS firmware_releases_code_live_idx
  ON firmware_releases (version_code) WHERE yanked_at IS NULL;

-- 设备查询只走「未撤回 + 已发布 + 比当前新」，按版本倒序取最近几条
CREATE INDEX IF NOT EXISTS firmware_releases_live_idx
  ON firmware_releases (version_code DESC) WHERE yanked_at IS NULL;
