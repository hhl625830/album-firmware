-- V1.8 T12：最小成员加入。
--
-- 本文件**不重建表、不删既有列**：member_invites 由 V1.7 的
-- `202612131200_member_ownership.sql` 建立（code / household_id / created_by_user_id /
-- expires_at / used_at / used_by_user_id / created_at）。设计稿写的是"新表"，
-- 那是审计时 member/ 尚为空的旧快照；照稿 CREATE 会撞主键并要求删既有列，属于倒退。
--
-- ⚠️ 顺序陷阱：本文件版本号(121200) **早于** V1.7 建表文件(131200)，
-- 迁移按文件名排序执行。因此这里必须先 `CREATE TABLE IF NOT EXISTS` 一个与 V1.7
-- **完全同构**的表（含 created_by_user_id），再 ADD COLUMN 两个 T12 新列。
-- 新库：本文件建表 → V1.7 的 CREATE 变成 no-op，但它的索引/其他 ALTER 照常跑；
-- 老库：本文件 CREATE 是 no-op → 只补两列，V1.7 行为逐字节不变。
-- 两种顺序下 created_by_user_id 都存在，V1.7 的 invite() INSERT 不会断。
--
-- T12 需要的两个新语义：
--   role      —— 只许 'member'（T12 不引入角色分级，owner 由 V1.7 既有体系保证）
--   invited_by—— 谁签发了这张码（与既有 created_by_user_id 同义，保留旧列给 V1.7 路由）
-- TTL 保持 V1.7 现状（24h），不改已提交行为。
--
-- 只前滚、可重复执行（全部 IF NOT EXISTS + DO $$ 守卫，不 seed）。
CREATE TABLE IF NOT EXISTS member_invites (
  code               text PRIMARY KEY,
  household_id       uuid NOT NULL REFERENCES households(id),
  created_by_user_id uuid,
  expires_at         timestamptz NOT NULL,
  used_at            timestamptz,
  used_by_user_id    uuid,
  created_at         timestamptz NOT NULL DEFAULT now()
);

ALTER TABLE member_invites ADD COLUMN IF NOT EXISTS role text NOT NULL DEFAULT 'member';
ALTER TABLE member_invites ADD COLUMN IF NOT EXISTS invited_by uuid;

DO $$
BEGIN
  IF NOT EXISTS (SELECT 1 FROM pg_constraint WHERE conname = 'member_invites_role_check') THEN
    ALTER TABLE member_invites
      ADD CONSTRAINT member_invites_role_check CHECK (role = 'member');
  END IF;
END $$;
