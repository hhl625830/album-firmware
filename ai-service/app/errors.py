"""统一错误体（设计 §8.3：ai-service 返回 `{code, message}`）。

为什么单独一个模块而不是在路由里 raise HTTPException：
FastAPI 的 HTTPException 会把 detail 包成 `{"detail": ...}`，与设计约定的
`{code, message}` 形状不同。后端 asr-client 只关心状态码，但**人**排障时会直接
`curl` 这个服务，形状不一致会让「按文档 curl 一次」这件事失效 —— 而 PRD §9
把「能用 curl 复现」当作验收标准之一。

code 取值（设计 §8.3）：
    INVALID_AUDIO / TOO_LONG / UPSTREAM_TIMEOUT / UPSTREAM_ERROR / CIRCUIT_OPEN
另加 QUOTA_EXCEEDED（户级预算/频率熔断，对应后端 429 RATE_LIMITED）。
"""

from __future__ import annotations


class ApiError(Exception):
    """带 HTTP 状态码与机器可读 code 的异常；由 main.py 的处理器转成 `{code, message}`。"""

    def __init__(self, status_code: int, code: str, message: str) -> None:
        super().__init__(message)
        self.status_code = status_code
        self.code = code
        self.message = message
