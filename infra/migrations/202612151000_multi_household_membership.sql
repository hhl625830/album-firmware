-- V1.8+：多活跃户成员身份。只前滚、可重复执行。
--
-- 产品决策：一个人可以同时属于多个 household；加入新家只新增一条成员关系，
-- 不退出旧家、不搬任何数据。旧户 owner / 相框 / 资产 / 命令 / place epoch 原样。
--
-- R4（一户恰一 owner）继续由 members_one_owner_idx 守住；
-- R5（一用户恰一活跃户）由产品决策放开，所以这里只 DROP R5 的唯一索引。
DROP INDEX IF EXISTS members_one_active_household_idx;

-- 当前户：只做"用户级偏好"，不参与授权。授权判据永远只有 members 活跃行。
ALTER TABLE users ADD COLUMN IF NOT EXISTS active_household_id uuid;

-- 幂等 backfill：只给"恰好一个活跃户"的 user 填其唯一户；
-- 多户 user 留 NULL，强制首次登录/切换时选一次（needs_selection）。
UPDATE users u
   SET active_household_id = (
         SELECT m.household_id FROM members m
          WHERE m.user_id = u.id AND m.left_at IS NULL
          LIMIT 1
       )
 WHERE u.active_household_id IS NULL
   AND (SELECT count(*) FROM members m WHERE m.user_id = u.id AND m.left_at IS NULL) = 1
   AND u.active_household_id IS DISTINCT FROM (
         SELECT m.household_id FROM members m
          WHERE m.user_id = u.id AND m.left_at IS NULL
          LIMIT 1
       );

-- 家庭名可区分：老户原名恒为 '我的家'（多个户就叫不出区别），
-- 一次性补上 MMDD + 户号前 4 位；WHERE name='我的家' 天然幂等（第二次 0 行）。
UPDATE households
   SET name = '我的家·' || to_char(created_at, 'MMDD') || '-' || left(id::text, 4)
 WHERE name = '我的家';
