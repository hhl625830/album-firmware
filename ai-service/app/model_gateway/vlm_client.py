"""model_gateway/vlm_client.py — VLM 图片描述的唯一出网关口

**与 ASR 的 ModelGateway 平行，不重构它**（设计 §0 / §4.2）：复用域无关的
CircuitBreaker，但 provider 协议、gateway 类独立；**不实例化 Metering**
（VLM 是异步后台，音频毫秒语义不适用；household_id 只透传到 ai-service 审计）。

调用顺序：
    1. breaker.allow() —— 打开期直接 502，不等超时
    2. 逐供应商 × max_attempts：
       - timeout / client → 不重试、不换供应商（拥塞/请求形状错，换个也一样）
       - network / server → 重试 1 次（+退避），仍失败才换备用
    3. 成功 on_success；错误只抛固定 message 的 ApiError，绝不把供应商正文带进日志
"""

from __future__ import annotations

import asyncio
import time

from ..caption.config import CaptionSettings
from ..errors import ApiError
from .circuit import CircuitBreaker
from .providers import CaptionResult, VlmError, VlmProvider
from .providers.vlm_mock import MockVlmProvider
from .providers.vlm_openai_compat import OpenAICompatVlmProvider


def build_vlm_providers(settings: CaptionSettings) -> list[VlmProvider]:
    """按配置装配主 + 备；不认识的名字直接抛，启动即失败。"""
    providers: list[VlmProvider] = []
    for name in settings.providers:
        if name == "mock":
            providers.append(MockVlmProvider())
        elif name == "openai_compat":
            if not settings.base_url or not settings.api_key:
                raise RuntimeError("VLM_PROVIDER=openai_compat 需要 VLM_BASE_URL 与 VLM_API_KEY")
            providers.append(
                OpenAICompatVlmProvider(settings.base_url, settings.api_key, settings.model)
            )
        else:
            raise RuntimeError(f"未知的 VLM 供应商：{name}")
    return providers


class VlmGateway:
    """图片描述通道；只持有熔断状态（**没有 metering 属性**），进程级单例。"""

    def __init__(
        self,
        providers: list[VlmProvider],
        settings: CaptionSettings,
        breaker: CircuitBreaker | None = None,
    ) -> None:
        if not providers:
            raise RuntimeError("至少需要一个 VLM 供应商")
        self._providers = providers
        self._settings = settings
        self._breaker = breaker or CircuitBreaker(
            fail_threshold=settings.circuit_fail_threshold,
            window_ms=settings.circuit_window_ms,
            open_ms=settings.circuit_open_ms,
        )

    @property
    def breaker(self) -> CircuitBreaker:
        return self._breaker

    async def describe(self, image_bytes: bytes, household_id: str) -> CaptionResult:
        """描述一份 L0 字节。

        Args:
            image_bytes: worker 从 `layers.L0.key` 读出的原字节（已去标识化、长边≤1024）
            household_id: 审计字段，仅保留在签名里；**绝不下发模型**

        Raises:
            ApiError: 502 CIRCUIT_OPEN / 504 UPSTREAM_TIMEOUT / 502 UPSTREAM_ERROR
        """
        del household_id  # 审计用：不下发模型，也不参与任何 provider 选择
        if not self._breaker.allow(_now_ms()):
            raise ApiError(502, "CIRCUIT_OPEN", "视觉描述服务熔断中，请稍后再试")

        timeout_s = self._settings.timeout_ms / 1000.0
        for provider in self._providers:
            for attempt in range(1, self._settings.max_attempts + 1):
                try:
                    result = await provider.describe(image_bytes, timeout_s)
                except VlmError as exc:
                    self._breaker.on_failure(_now_ms())
                    if exc.kind == "timeout":
                        # 超时不重试也不换供应商：换过去大概率同样超时，只把延迟翻倍
                        raise ApiError(504, "UPSTREAM_TIMEOUT", "视觉描述超时") from exc
                    if exc.kind == "client":
                        raise ApiError(502, "UPSTREAM_ERROR", "视觉描述服务拒绝了请求") from exc

                    retryable = exc.kind in ("network", "server")
                    if retryable and attempt < self._settings.max_attempts:
                        await asyncio.sleep(self._settings.retry_delay_ms / 1000.0)
                        continue
                    break  # 换下一个供应商（若有）

                self._breaker.on_success()
                return result

        # 固定文案：last_error.message 可能夹带模型输出，绝不外泄到日志/响应体
        raise ApiError(502, "UPSTREAM_ERROR", "视觉描述服务不可用")


def build_gateway(settings: CaptionSettings) -> VlmGateway:
    """装配：配置 → 供应商列表 → gateway。main/router 只调用这一个函数。"""
    return VlmGateway(build_vlm_providers(settings), settings)


def _now_ms() -> int:
    return int(time.monotonic() * 1000)
