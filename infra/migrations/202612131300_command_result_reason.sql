-- 202612131300_command_result_reason.sql
-- V1.7 P0-2（T26）：把"相框为什么没换图"从固件带到文案。只前滚、可重复执行。
--
-- 老固件不传 reason → 存 NULL → 客户端走兜底文案，行为与今天逐字节等价。
-- 未知 reason 也存 NULL（由 command.controller 白名单处丢弃），
-- 不让一条脏 reason 让整个 ack 失败（规则 R5：新增字段一律可选）。

ALTER TABLE pending_commands ADD COLUMN IF NOT EXISTS execution_result_reason text;

DO $$
BEGIN
  IF NOT EXISTS (SELECT 1 FROM pg_constraint WHERE conname = 'pending_commands_result_reason_check') THEN
    ALTER TABLE pending_commands
      ADD CONSTRAINT pending_commands_result_reason_check
      CHECK (execution_result_reason IS NULL OR execution_result_reason IN
             ('busy_watching', 'superseded', 'unsupported', 'asset_gone', 'storage_full', 'decode_failed'));
  END IF;
END $$;

-- 命令表跨户隔离的索引补充：既有 pending_commands_device_idx 只按 (device_id, generation)，
-- 而 now_showing / last_commands / voidPendingForHousehold 三个查询都带 household_id。
CREATE INDEX IF NOT EXISTS pending_commands_hh_device_idx
  ON pending_commands (household_id, device_id, created_at DESC);
