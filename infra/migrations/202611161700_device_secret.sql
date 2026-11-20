-- 202611161700_device_secret.sql
-- 设备长期凭据：解决「设备令牌 24h 到期后无法续期」的阻断性缺陷。
--
-- 为什么必须有这一层：
--   会话令牌 30min、设备令牌 24h，但设备端没有 refresh token 机制。第 25 小时
--   设备拿着一张过期令牌，所有接口 401，相框永久黑屏，且没有任何自救路径。
--   做法：配对成功时下发一次性 device_secret（设备存 NVS，永不过期），
--   设备用它换 24h 访问令牌；服务端只存 sha256(secret)，不存明文。

ALTER TABLE devices ADD COLUMN IF NOT EXISTS secret_hash text;

-- 已绑定的老设备没有 secret_hash，下次配对时会补上；此处不设 NOT NULL 以兼容存量行。
COMMENT ON COLUMN devices.secret_hash IS 'sha256(device_secret) 十六进制；NULL 表示尚未下发长期凭据';
