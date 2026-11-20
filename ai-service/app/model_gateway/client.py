"""model_gateway/client.py — 唯一出网口：超时 / 重试 / 熔断 / 主备 / 计量

调用顺序（每一步都有理由，不要重排）：

    1. 计量自检（metering.check）—— 在出网之**前**判配额，否则先花钱再拒绝；
    2. 熔断自检（breaker.allow）—— 打开期直接 502，不等超时；
    3. 逐供应商尝试：单次超时 2500ms，连接错误 / 5xx 重试 1 次（+200ms），
       **超时不重试**；
    4. 成功后记一次计量（按音频毫秒）。

「超时不重试」是这层的核心纪律：超时说明下游已经在排队，再发一次只会让队列
更长、让所有用户的 p99 一起变差。它和「连接错误重试」的区别看起来很小，
后果完全不同 —— 前者是拥塞，后者是瞬时故障。
"""

from __future__ import annotations

import asyncio
import time

from ..config import Settings
from ..errors import ApiError
from .circuit import CircuitBreaker
from .metering import Metering, QuotaExceeded
from .providers import AsrProvider, ProviderError, ProviderResult
from .providers.mock import MockProvider
from .providers.openai_compat import OpenAICompatProvider


def build_providers(settings: Settings) -> list[AsrProvider]:
    """按配置装配供应商列表（主 + 可选备）。

    供应商名不认识时**不静默跳过**：直接抛错，让服务在启动自检时就失败。
    一个拼错的 ASR_PROVIDER 若被忽略，运行时会一直用 mock 识别，
    而日志上完全看不出来「生产在跑桩」—— 那种故障最贵。
    """
    providers: list[AsrProvider] = []
    for name in settings.providers:
        if name == "mock":
            providers.append(MockProvider())
        elif name == "openai_compat":
            if not settings.base_url or not settings.api_key:
                raise RuntimeError("ASR_PROVIDER=openai_compat 需要 ASR_BASE_URL 与 ASR_API_KEY")
            providers.append(
                OpenAICompatProvider(settings.base_url, settings.api_key, settings.model)
            )
        else:
            raise RuntimeError(f"未知的 ASR 供应商：{name}")
    return providers


class ModelGateway:
    """把「音频字节」变成「文本」的唯一通道。"""

    def __init__(
        self,
        providers: list[AsrProvider],
        settings: Settings,
        metering: Metering | None = None,
        breaker: CircuitBreaker | None = None,
    ) -> None:
        if not providers:
            raise RuntimeError("至少需要一个 ASR 供应商")
        self._providers = providers
        self._settings = settings
        self._metering = metering or Metering(
            window_ms=settings.metering_window_ms,
            window_calls=settings.metering_window_calls,
            daily_audio_budget_ms=settings.daily_audio_budget_ms,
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

    async def transcribe(
        self,
        wav_bytes: bytes,
        household_id: str,
        request_id: str | None = None,
        audio_ms: int = 0,
        mock_text: str | None = None,
    ) -> ProviderResult:
        """识别一段 WAV。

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
            raise ApiError(502, "CIRCUIT_OPEN", "语音识别服务熔断中，请稍后再试")

        timeout_s = self._settings.timeout_ms / 1000.0
        last_error: ProviderError | None = None

        for index, provider in enumerate(self._providers):
            for attempt in range(1, self._settings.max_attempts + 1):
                try:
                    result = await provider.transcribe(
                        wav_bytes, self._settings.language, timeout_s, mock_text
                    )
                except ProviderError as exc:
                    last_error = exc
                    if exc.kind == "timeout":
                        # 超时不重试、也不换供应商：换过去大概率同样超时，
                        # 只是把延迟翻倍（设备只剩 6.5s 预算）
                        self._breaker.on_failure(_now_ms())
                        raise ApiError(504, "UPSTREAM_TIMEOUT", "语音识别超时，请再说一次") from exc

                    if exc.kind == "client":
                        # 4xx 是我们的请求形状问题，重试与换供应商都无意义
                        self._breaker.on_failure(_now_ms())
                        raise ApiError(502, "UPSTREAM_ERROR", "语音识别上游拒绝了请求") from exc

                    self._breaker.on_failure(_now_ms())
                    retryable = exc.kind in ("network", "server")
                    is_last_attempt = attempt >= self._settings.max_attempts
                    if retryable and not is_last_attempt:
                        await asyncio.sleep(self._settings.retry_delay_ms / 1000.0)
                        continue
                    break  # 换下一个供应商（若有）

                self._breaker.on_success()
                self._metering.charge(household_id, audio_ms, _now_ms())
                return result

        # 全部供应商 × 全部尝试都失败
        detail = last_error.message if last_error else "未知错误"
        raise ApiError(502, "UPSTREAM_ERROR", f"语音识别不可用：{detail}")


def build_gateway(settings: Settings) -> ModelGateway:
    """装配：配置 → 供应商列表 → gateway。main.py 只调用这一个函数。"""
    return ModelGateway(build_providers(settings), settings)


def _now_ms() -> int:
    return int(time.monotonic() * 1000)
