"""providers — 具体供应商适配。

只做「一次调用」：发请求、解析响应、把异常归一成 ProviderError。
**不做**重试、熔断、计量 —— 那是 client.py 的职责。分开的好处是：
新增一个供应商只需要写 40 行 HTTP 适配，不必再实现一遍重试逻辑。
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Optional, Protocol


@dataclass(frozen=True)
class ProviderResult:
    """一次成功识别的结果（字段与 `TranscribeResponse` 同形）。"""

    text: str
    confidence: float
    provider: str
    ms: int


class ProviderError(Exception):
    """供应商调用失败，`kind` 决定上层怎么处理。

    kind:
        timeout  超时 —— **不重试**（下游已在排队，再发只会压得更深）
        server   5xx —— 重试一次，再失败换下一个供应商
        client   4xx —— 我们的请求形状不对，重试无意义
        network  连不上 / DNS / 连接被重置 —— 重试一次
    """

    def __init__(self, kind: str, message: str, status: int = 0) -> None:
        super().__init__(message)
        self.kind = kind
        self.message = message
        self.status = status


class AsrProvider(Protocol):
    """ASR 供应商接口。实现只有两个：mock（默认）与 openai_compat（生产）。"""

    name: str

    async def transcribe(
        self,
        wav_bytes: bytes,
        language: str,
        timeout_s: float,
        mock_text: Optional[str] = None,
    ) -> ProviderResult:
        ...  # pragma: no cover - Protocol


# ==================== 向量化（语义检索）====================
# 与 ASR 平行的一套协议/结果类型，**不动上面任何 ASR 定义**。
# 复用 ProviderError 的 kind 语义（timeout/server/client/network），
# 因此单独取一个别名 EmbedError，让 embedding 侧的报错一眼可辨来源。


@dataclass(frozen=True)
class EmbeddingResult:
    """一次成功向量化的结果（字段与 `SearchQueryResponse` 同形）。"""

    vector: list[float]
    provider: str
    ms: int


class EmbedError(ProviderError):
    """向量供应商调用失败。kind 语义完全复用 ``ProviderError``。"""

    pass


class EmbeddingProvider(Protocol):
    """向量化供应商接口：mock（默认，确定性哈希）与 openai_compat（生产）。"""

    name: str

    async def embed(self, text: str, timeout_s: float) -> EmbeddingResult:
        ...  # pragma: no cover - Protocol


# ==================== VLM 图片描述（本次新增）====================
# 与 ASR / Embedding 平行的第三套协议/结果类型，**上面任何定义一行不动**。
# 复用 ProviderError 的 kind 语义（timeout/server/client/network），
# 单独取一个别名 VlmError，让图片描述侧的报错一眼可辨来源。
# VlmGateway 只持有 CircuitBreaker，**不实例化 Metering**。


@dataclass(frozen=True)
class CaptionResult:
    """一次成功描述的结果（字段与 `CaptionResponse` 同形）。"""

    caption: str
    tags: list[str]
    provider: str
    ms: int


class VlmError(ProviderError):
    """VLM 供应商调用失败。kind 语义完全复用 ``ProviderError``。"""

    pass


class VlmProvider(Protocol):
    """图片描述供应商接口：mock（默认，确定性）与 openai_compat（生产）。"""

    name: str

    async def describe(self, image_bytes: bytes, timeout_s: float) -> CaptionResult:
        ...  # pragma: no cover - Protocol
