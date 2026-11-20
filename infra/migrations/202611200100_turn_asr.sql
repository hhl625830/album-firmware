-- 语音轮次的 ASR 元数据（PRD P0-5 / P0-11：turns 要能回答「这次是语音还是文字、
-- 识别花了多久、录音多长」）。
--
-- 只加三列，不动既有列：
--   * `text`      —— 复用（transcript 就是文本，另开一列会让「一次检索一句话」
--                    在两张表/两列里各存一份，迟早不一致）；
--   * `modality`  —— 复用（既有值 'text'，语音写 'voice'；ConversationService
--                    早就支持传 modality 了，本次只是第一次真的传 'voice'）。
--
-- 三列都可空：文字检索的 turn 没有 ASR，NULL 就是「不适用」，比填 0 更诚实
-- （0ms 的 ASR 是假的，NULL 能被聚合函数正确跳过）。
--
-- 只前滚、可重放：全部 IF NOT EXISTS，且不改任何既有列的类型/约束。
ALTER TABLE turns ADD COLUMN IF NOT EXISTS asr_ms       integer;
ALTER TABLE turns ADD COLUMN IF NOT EXISTS asr_provider text;
ALTER TABLE turns ADD COLUMN IF NOT EXISTS audio_ms     integer;
