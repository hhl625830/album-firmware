-- 202612131200_member_ownership.sql
-- V1.7 P0-1（T23）：成员归属骨架。**只前滚、可重复执行**。
--
-- 执行语义：本文件由 `db.exec()` 整文件多语句执行，**不在事务里**（common/db.ts:250-256）。
-- 因此 `IF NOT EXISTS` 只能保护 DDL；文件里唯一的非 DDL 步骤（role 归正 UPDATE）
-- 必须把幂等条件写进 `WHERE ... IS DISTINCT FROM`，否则重放会改 `updated_at`、
-- 也无法在"半执行"后自愈。
--
-- **顺序是硬要求**：
--   ① 加列（left_at 等）→ ② 归正 role → ③ 建「一户恰一 active owner」唯一索引。
-- 反过来（先建索引）时，存量「一户多 owner」（现行 `role DEFAULT 'owner'`，所有历史行
-- 全是 owner）会让 CREATE UNIQUE INDEX 直接失败，而文件已执行到一半。

/* ---------- ① 列 ---------- */

ALTER TABLE members ADD COLUMN IF NOT EXISTS left_at            timestamptz;
ALTER TABLE members ADD COLUMN IF NOT EXISTS removed_by_user_id uuid;
ALTER TABLE members ADD COLUMN IF NOT EXISTS display_name       text NOT NULL DEFAULT '';
ALTER TABLE members ADD COLUMN IF NOT EXISTS updated_at         timestamptz NOT NULL DEFAULT now();

-- role 的 `DEFAULT 'owner'` 必须去掉：新行由服务端显式写 owner / member，
-- 留默认等于留一个"忘了写 role 就变成户主"的坑。
-- 对无默认值的列执行 DROP DEFAULT 是 no-op，重放安全。
ALTER TABLE members ALTER COLUMN role DROP DEFAULT;

/* ---------- ② role 历史行归正（唯一非 DDL 步骤，靠 IS DISTINCT FROM 幂等） ---------- */

-- 每户最早加入者（created_at, id 稳定排序）为 owner，其余降为 member。
-- 第二次执行命中 0 行：`IS DISTINCT FROM` 让已是正确值的行不参与更新。
WITH ranked AS (
  SELECT id,
         row_number() OVER (PARTITION BY household_id ORDER BY created_at, id) AS rn
    FROM members
   WHERE left_at IS NULL
)
UPDATE members m
   SET role = CASE WHEN r.rn = 1 THEN 'owner' ELSE 'member' END,
       updated_at = now()
  FROM ranked r
 WHERE m.id = r.id
   AND m.role IS DISTINCT FROM (CASE WHEN r.rn = 1 THEN 'owner' ELSE 'member' END);

-- 归正之后再上 CHECK：顺序反过来时，若历史里有第三种 role 值，加约束就失败。
DO $$
BEGIN
  IF NOT EXISTS (SELECT 1 FROM pg_constraint WHERE conname = 'members_role_check') THEN
    ALTER TABLE members ADD CONSTRAINT members_role_check CHECK (role IN ('owner', 'member'));
  END IF;
END $$;

-- 规则 R5 的结构前提体检：一个 user 不得同时有两个 active household。
-- 命中则说明历史数据已违反 R5 —— 设计 §1.3 要求**先出人工迁移单**（不自动删人），
-- 所以这里只给一条中文报错终止迁移，而不是靠 CREATE UNIQUE INDEX 抛一条看不懂的错。
DO $$
DECLARE dup_users int;
BEGIN
  SELECT count(*) INTO dup_users
    FROM (SELECT user_id FROM members WHERE left_at IS NULL
           GROUP BY user_id HAVING count(*) > 1) d;
  IF dup_users > 0 THEN
    RAISE EXCEPTION
      'members 存在一微信号多户的历史行（% 个 user，规则 R5）。按设计需人工迁移单处理，迁移在此终止；不会自动删人。', dup_users;
  END IF;
END $$;

/* ---------- ③ 唯一索引：把两条产品规则钉在库层面 ---------- */

-- R4：一户恒有且仅有**一个** active owner（禁止无主/多主 household）
CREATE UNIQUE INDEX IF NOT EXISTS members_one_owner_idx
  ON members (household_id) WHERE role = 'owner' AND left_at IS NULL;

-- R5：一个 user 同时只属**一个** active household
CREATE UNIQUE INDEX IF NOT EXISTS members_one_active_household_idx
  ON members (user_id) WHERE left_at IS NULL;

-- 成员列表 / MemberGuard 每请求查询都走这条
CREATE INDEX IF NOT EXISTS members_active_idx
  ON members (household_id, created_at) WHERE left_at IS NULL;

/* ---------- 「码 → 人」的归属载体 ---------- */

-- **不能复用 claim_codes**：那张表的消费主体是设备 SN（`claimed_sn`），
-- 混用即开一条"用家庭成员邀请码抢设备"的串户入口。
CREATE TABLE IF NOT EXISTS member_invites (
  code               text PRIMARY KEY,          -- 6 位数字（生成时避开易混字符）
  household_id       uuid NOT NULL REFERENCES households(id),
  created_by_user_id uuid,
  expires_at         timestamptz NOT NULL,      -- now() + 24h
  used_at            timestamptz,               -- 一次性
  used_by_user_id    uuid,                      -- 谁消费的（审计「谁进的户」）
  created_at         timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS member_invites_hh_idx ON member_invites (household_id, created_at DESC);

/* ---------- 归属落实所需的其余两列 ---------- */

-- 仅溯源、永不参与授权（规则 R3）：历史行恒 NULL，接口返回 uploaded_by: null
ALTER TABLE assets ADD COLUMN IF NOT EXISTS uploaded_by_user_id uuid;
CREATE INDEX IF NOT EXISTS assets_uploaded_by_idx ON assets (household_id, uploaded_by_user_id);

-- 解散 = 软删户，不动任何历史行（成员的 left_at 与设备的 unbound_at 才是行为开关）
ALTER TABLE households ADD COLUMN IF NOT EXISTS dissolved_at timestamptz;
