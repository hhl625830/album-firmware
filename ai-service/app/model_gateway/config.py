"""model_gateway/config.py — gateway 层的**唯一常量来源**

为什么不放在 app/config.py：这些数字是「调用策略」的参数（超时、重试、熔断、
计量窗口），它们的含义只在 gateway 内有解释。app/config.py 只负责**读环境变量**，
把默认值指向这里 —— 于是「默认 2500ms」这件事全仓只有一处字面量。

改任何一个数字前请先读设计 §2.10b 的三级超时表：
    设备 socket 2500 / 设备整体 6500 / 后端 ASR 3000 / 路由守护 6000 /
    **ai-service 单次 2500** / 重试 +200 / 熔断 5 次 30s → 打开 30s
内层必须严格小于外层，否则外层先放弃、内层还在计费。
"""

from __future__ import annotations

# ---- 单次调用预算 ----
DEFAULT_TIMEOUT_MS = 2_500
DEFAULT_RETRY_DELAY_MS = 200
DEFAULT_MAX_ATTEMPTS = 2  # 1 次正常 + 1 次重试（连接错误 / 5xx）

# ---- 熔断 ----
DEFAULT_CIRCUIT_FAIL_THRESHOLD = 5
DEFAULT_CIRCUIT_WINDOW_MS = 30_000
DEFAULT_CIRCUIT_OPEN_MS = 30_000

# ---- 计量（按 household）----
DEFAULT_METERING_WINDOW_MS = 60_000
DEFAULT_METERING_WINDOW_CALLS = 30
DEFAULT_DAILY_AUDIO_BUDGET_MS = 600_000  # 单户每日 10 分钟音频

# ---- 已实现的供应商名（拼错即启动失败，不静默退回 mock）----
PROVIDER_NAMES = ("mock", "openai_compat")

# ---- 供应商默认模型名（openai_compat）----
DEFAULT_MODEL = "whisper-1"
