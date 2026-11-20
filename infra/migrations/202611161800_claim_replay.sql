-- 配对码重放：设备侧「已发出 claim，但响应在途中丢失」是必然而非例外
-- （Wi-Fi 刚连上、老人把相框拔了电、云端恰好重启）。若第二次同码同 SN 直接
-- 409 CLAIM_CODE_USED，结果是：配对码被消费、设备手里没有 device_secret、
-- 用户只能回手机重新生成一次码 —— 一个动作变成两个流程。
--
-- 因此记录「这个码是被哪台 SN 消费的」：同 SN 重放重新下发凭据（旧 secret 反正
-- 没送达，作废重发），不同 SN 一律 409。claim 因此变成"幂等于同一台设备"。
ALTER TABLE claim_codes ADD COLUMN IF NOT EXISTS claimed_sn text;

CREATE INDEX IF NOT EXISTS idx_claim_codes_claimed_sn
  ON claim_codes (claimed_sn)
  WHERE claimed_sn IS NOT NULL;
