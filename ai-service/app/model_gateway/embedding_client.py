"""model_gateway/embedding_client.py — 向量化的唯一出网关口

**与 ASR 的 ModelGateway 平行，不重构它**（架构 §〇.3）：复用 config.py /
circuit.py / metering.py，但 provider 协议、gateway 类独立。ASR 链路已上线且有
测试，泛化协议会同时动 4 个文件 + 4 组测试，回归面不可接受。

调用顺序与 ASR 一致：
    1. metering.check —— 出网前判配额（按 household，按调用次数，不按毫秒）
    2. breaker.allow  —— 打开期直接 502，不等超时
    3. 逐供应商尝试：单次 2500ms；连接错误 / 5xx 重试 1 次（+200ms）；**超时不重试**
    4. 成功后 charge（记一次调用）并 on_success
"""

from __future__ import annotations

import asyncio
import time

from ..config import SearchSettings
from ..errors import ApiError
from .circuit import CircuitBreaker
from .metering import Metering, QuotaExceeded
from .providers import EmbeddingProvider, EmbedError
from .providers.embedding_mock import MockEmbeddingProvider
from .providers.embedding_openai_compat import OpenAICompatEmbeddingProvider
from .providers import EmbeddingResult


def build_embedding_providers(settings: SearchSettings) -> list[EmbeddingProvider]:
    """按配置装配主 + 备；不认识的名字直接抛，启动即失败。"""
    providers: list[EmbeddingProvider] = []
    for name in settings.providers:
        if name == "mock":
            providers.append(MockEmbeddingProvider(settings.embed_dim))
        elif name == "openai_compat":
            if not settings.base_url or not settings.api_key:
                raise RuntimeError("SEARCH_PROVIDER=openai_compat 需要 SEARCH_BASE_URL 与 SEARCH_API_KEY")
            providers.append(
                OpenAICompatEmbeddingProvider(
                    settings.base_url, settings.api_key, settings.model, settings.embed_dim
                )
            )
        else:
            raise RuntimeError(f"未知的 SEARCH 供应商：{name}")
    return providers


class EmbeddingGateway:
    """文本 → 向量的唯一通道；持有熔断与计量状态，进程级单例。"""

    def __init__(
        self,
        providers: list[EmbeddingProvider],
        settings: SearchSettings,
        metering: Metering | None = None,
        breaker: CircuitBreaker | None = None,
    ) -> None:
        if not providers:
            raise RuntimeError("至少需要一个向量供应商")
        self._providers = providers
        self._settings = settings
        # 向量检索按「调用次数」计量：daily budget 设 0 表示不设额度，
        # 频率窗口仍由 metering.check 统计（架构 §七.11）
        self._metering = metering or Metering(
            window_ms=settings.metering_window_ms,
            window_calls=settings.metering_window_calls,
            daily_audio_budget_ms=0,
        )
        self._breaker = breaker or CircuitBreaker(
            fail_threshold=settings.circuit_fail_threshold,
            window_ms=settings.circuit_window_ms,
            open_ms=settings.circuit_open_ms,
        )

    @property
    def metering(self) -> Metering:
        return self._metering

    @property
    def breaker(self) -> CircuitBreaker:
        return self._breaker

    async def embed(self, text: str, household_id: str) -> EmbeddingResult:
        """向量化一段文本。

        Raises:
            ApiError: 429 QUOTA_EXCEEDED / 502 CIRCUIT_OPEN / 504 UPSTREAM_TIMEOUT /
                      502 UPSTREAM_ERROR
        """
        now_ms = _now_ms()
        try:
            self._metering.check(household_id, now_ms)
        except QuotaExceeded as exc:
            raise ApiError(429, "QUOTA_EXCEEDED", exc.message) from exc

        if not self._breaker.allow(now_ms):
            raise ApiError(502, "CIRCUIT_OPEN", "向量服务熔断中，请稍后再试")

        timeout_s = self._settings.timeout_ms / 1000.0
        last_error: EmbedError | None = None

        for provider in self._providers:
            for attempt in range(1, self._settings.max_attempts + 1):
                try:
                    result = await provider.embed(text, timeout_s)
                except EmbedError as exc:
                    last_error = exc
                    if exc.kind == "timeout":
                        # 超时不重试也不换供应商：换过去大概率同样超时，只把延迟翻倍
                        self._breaker.on_failure(_now_ms())
                        raise ApiError(504, "UPSTREAM_TIMEOUT", "向量化超时") from exc
                    if exc.kind == "client":
                        self._breaker.on_failure(_now_ms())
                        raise ApiError(502, "UPSTREAM_ERROR", "向量服务拒绝了请求") from exc

                    self._breaker.on_failure(_now_ms())
                    retryable = exc.kind in ("network", "server")
                    if retryable and attempt < self._settings.max_attempts:
                        await asyncio.sleep(self._settings.retry_delay_ms / 1000.0)
                        continue
                    break  # 换下一个供应商（若有）

                self._breaker.on_success()
                self._metering.charge(household_id, 1, _now_ms())
                return result

        detail = last_error.message if last_error else "未知错误"
        raise ApiError(502, "UPSTREAM_ERROR", f"向量服务不可用：{detail}")


def build_embedding_gateway(settings: SearchSettings) -> EmbeddingGateway:
    """装配：配置 → 供应商列表 → gateway。main/router 只调用这一个函数。"""
    return EmbeddingGateway(build_embedding_providers(settings), settings)


def _now_ms() -> int:
    return int(time.monotonic() * 1000)
