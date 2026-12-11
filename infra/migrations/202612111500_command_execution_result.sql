ALTER TABLE pending_commands
  ADD COLUMN IF NOT EXISTS execution_result text;

DO $$
BEGIN
  IF NOT EXISTS (
    SELECT 1
      FROM pg_constraint
     WHERE conname = 'pending_commands_execution_result_check'
  ) THEN
    ALTER TABLE pending_commands
      ADD CONSTRAINT pending_commands_execution_result_check
      CHECK (execution_result IS NULL OR execution_result IN ('displayed', 'failed', 'ignored'));
  END IF;
END $$;
