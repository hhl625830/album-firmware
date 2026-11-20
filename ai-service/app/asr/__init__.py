"""asr — 语音识别子域（b64 → WAV 校验 → model-gateway → 文本）

与后端的边界：
    后端只把「音频字节 + household_id」给我们，拿回「文本 + 置信度 + provider + ms」。
    空文本（用户没说话）用 `text=""` 表达 —— 这个子域的响应 schema 里没有
    `status` 字段（设计 §4.7），「空」这件事由后端映射成 `asr.status=empty`。
"""
