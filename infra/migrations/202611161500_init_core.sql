-- 202611161500_init_core.sql
-- 最小可跑切片的基础表：账号 / 家庭 / 成员 / 设备 / 配对码 / 资产 / 上传 / 命令 / 幂等 / 检索轮次
-- 约定：主键 uuid 由应用层生成（crypto.randomUUID），不依赖 pgcrypto；时间一律 timestamptz UTC。

CREATE TABLE IF NOT EXISTS users (
  id          uuid PRIMARY KEY,
  openid      text NOT NULL UNIQUE,
  unionid     text,
  created_at  timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS households (
  id          uuid PRIMARY KEY,
  name        text NOT NULL DEFAULT '我的家',
  created_at  timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS members (
  id           uuid PRIMARY KEY,
  household_id uuid NOT NULL REFERENCES households(id),
  user_id      uuid NOT NULL REFERENCES users(id),
  role         text NOT NULL DEFAULT 'owner',
  created_at   timestamptz NOT NULL DEFAULT now(),
  UNIQUE (household_id, user_id)
);

CREATE TABLE IF NOT EXISTS devices (
  id                uuid PRIMARY KEY,
  household_id      uuid NOT NULL REFERENCES households(id),
  sn                text UNIQUE,
  name              text NOT NULL DEFAULT '相框',
  fw                text,
  -- 命令代次：只增不减，设备按它丢弃旧命令
  cmd_generation    bigint NOT NULL DEFAULT 0,
  acked_generation  bigint NOT NULL DEFAULT 0,
  -- 设备上报的缓存摘要（M2 由 dev/{id}/state 写入，本期恒 0）
  cache_count       integer NOT NULL DEFAULT 0,
  cache_bytes       bigint NOT NULL DEFAULT 0,
  last_seen_at      timestamptz,
  bound_at          timestamptz NOT NULL DEFAULT now(),
  unbound_at        timestamptz
);

CREATE INDEX IF NOT EXISTS devices_household_idx ON devices (household_id);

CREATE TABLE IF NOT EXISTS claim_codes (
  code         text PRIMARY KEY,
  household_id uuid NOT NULL REFERENCES households(id),
  expires_at   timestamptz NOT NULL,
  used_at      timestamptz,
  created_at   timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS assets (
  id             uuid PRIMARY KEY,
  household_id   uuid NOT NULL REFERENCES households(id),
  content_sha256 text NOT NULL,
  -- {L0:{key,etag,bytes,width,height}, L1:{...}, L2:{...}}
  layers         jsonb NOT NULL DEFAULT '{}'::jsonb,
  bytes          bigint NOT NULL DEFAULT 0,
  captured_at    timestamptz,
  upload_status  text NOT NULL DEFAULT 'pending',  -- pending | verified | failed
  index_status   text NOT NULL DEFAULT 'queued',    -- queued | processing | ready | failed
  created_at     timestamptz NOT NULL DEFAULT now(),
  deleted_at     timestamptz
);

-- 同户同内容只留一条：换票重传不能产生第二个 asset（契约缺口 2 的兜底）
CREATE UNIQUE INDEX IF NOT EXISTS assets_dedupe_idx
  ON assets (household_id, content_sha256) WHERE deleted_at IS NULL;
CREATE INDEX IF NOT EXISTS assets_household_created_idx ON assets (household_id, created_at DESC);

CREATE TABLE IF NOT EXISTS uploads (
  id             uuid PRIMARY KEY,
  household_id   uuid NOT NULL REFERENCES households(id),
  asset_id       uuid NOT NULL REFERENCES assets(id),
  content_sha256 text NOT NULL,
  layers         jsonb NOT NULL DEFAULT '[]'::jsonb,
  expires_at     timestamptz NOT NULL,
  confirmed_at   timestamptz,
  created_at     timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS uploads_household_idx ON uploads (household_id, created_at DESC);

CREATE TABLE IF NOT EXISTS pending_commands (
  id           uuid PRIMARY KEY,
  household_id uuid NOT NULL REFERENCES households(id),
  device_id    uuid NOT NULL REFERENCES devices(id),
  type         text NOT NULL,
  payload      jsonb NOT NULL DEFAULT '{}'::jsonb,
  generation   bigint NOT NULL,
  expires_at   timestamptz NOT NULL,
  delivered_at timestamptz,
  acked_at     timestamptz,
  created_at   timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS pending_commands_device_idx
  ON pending_commands (device_id, generation) WHERE acked_at IS NULL;

CREATE TABLE IF NOT EXISTS idempotency_keys (
  household_id uuid NOT NULL,
  key          text NOT NULL,
  method       text NOT NULL,
  path         text NOT NULL,
  status       integer,
  body         jsonb,
  created_at   timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (household_id, key)
);

CREATE TABLE IF NOT EXISTS turns (
  id           uuid PRIMARY KEY,
  household_id uuid NOT NULL REFERENCES households(id),
  user_id      uuid NOT NULL REFERENCES users(id),
  text         text NOT NULL,
  modality     text NOT NULL DEFAULT 'text',
  status       text NOT NULL,
  result       jsonb NOT NULL DEFAULT '{}'::jsonb,
  latency_ms   integer NOT NULL DEFAULT 0,
  created_at   timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS turns_household_idx ON turns (household_id, created_at DESC);
