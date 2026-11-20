-- 检索轮次的发起者可能不是「某个登录用户」，而是某台相框（语音/按键检索）。
--
-- 原 turns.user_id 是 NOT NULL，设备侧无法落一条合法轮次 —— 于是设备只能改走
-- 另一条不写 turns 的路径，两端各有一套「什么算一次检索」。放开为可空，
-- 并补 device_id，让「谁问的」在两种入口下都是同一列语义：用户或设备。
--
-- 只前滚、可重放（DROP NOT NULL 幂等；ADD COLUMN 带 IF NOT EXISTS）。
ALTER TABLE turns ALTER COLUMN user_id DROP NOT NULL;
ALTER TABLE turns ADD COLUMN IF NOT EXISTS device_id uuid REFERENCES devices(id) ON DELETE SET NULL;

CREATE INDEX IF NOT EXISTS turns_device_idx ON turns (device_id, created_at DESC);
