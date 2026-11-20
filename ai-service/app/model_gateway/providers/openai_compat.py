"""providers/openai_compat.py — 真实供应商适配（OpenAI 兼容的 `/v1/audio/transcriptions`）

覆盖境内多数「兼容 OpenAI 协议」的语音端点（这也是选它做唯一真实实现的原因：
换供应商只需改 base_url + model，不用改代码）。

必须完整实现（不能留 TODO）：
    产品要求「供应商定了之后只填 .env 三行就能切」，那这条路径就必须现在就
    是能跑的 —— 一个没写完的适配器等于把切换成本从「改 3 行」变成「再写一个模块」。

多部分表单而不是 base64 JSON：这些端点普遍只收 multipart/form-data。音频在这里
只在内存里组一次请求体，**不落盘**（PRD P0-10 的隐私硬线）。
"""

from __future__ import annotations

import time
from typing import Optional

import httpx

from . import ProviderError, ProviderResult


class OpenAICompatProvider:
    """OpenAI 兼容语音转写端点。

    Args:
        base_url: 例如 ``https://api.example.com``（不带末尾斜杠，不带 /v1）
        api_key: Bearer 令牌
        model: 模型名，例如 ``whisper-1`` / ``paraformer-v2``
        name: 日志与响应里显示的 provider 名（默认 ``openai-compat``）
    """

    name = "openai-compat"

    def __init__(
        self,
        base_url: str,
        api_key: str,
        model: str,
        *,
        name: str = "openai-compat",
    ) -> None:
        self.name = name
        self._endpoint = base_url.rstrip("/") + "/v1/audio/transcriptions"
        self._api_key = api_key
        self._model = model

    async def transcribe(
        self,
        wav_bytes: bytes,
        language: str,
        timeout_s: float,
        mock_text: Optional[str] = None,  # 真供应商忽略它（接口签名统一用）
    ) -> ProviderResult:
        started = time.perf_counter()
        files = {"file": ("audio.wav", wav_bytes, "audio/wav")}
        data = {"model": self._model, "language": language, "response_format": "json"}
        headers = {"authorization": f"Bearer {self._api_key}"}

        try:
            async with httpx.AsyncClient(timeout=timeout_s) as client:
                resp = await client.post(self._endpoint, files=files, data=data, headers=headers)
        except httpx.TimeoutException as exc:
            raise ProviderError("timeout", f"供应商超时（{timeout_s}s）") from exc
        except httpx.HTTPError as exc:
            # 连接被拒 / DNS / TLS / 连接重置 —— 都归为「瞬时网络」，值得重试一次
            raise ProviderError("network", f"供应商连接失败：{exc}") from exc

        if resp.status_code >= 500:
            raise ProviderError("server", f"供应商 5xx：{resp.status_code}", resp.status_code)
        if resp.status_code >= 400:
            raise ProviderError(
                "client",
                f"供应商 4xx：{resp.status_code} {resp.text[:200]}",
                resp.status_code,
            )

        try:
            body = resp.json()
        except ValueError as exc:
            raise ProviderError("server", "供应商返回的不是 JSON") from exc

        text = body.get("text")
        if not isinstance(text, str):
            raise ProviderError("server", "供应商响应缺少 text 字段")

        # 置信度：多数兼容端点不给。给 0.5 而不是 0 或 1 ——
        # 0 会被下游误判为「不可信」，1 会让「低置信标注」永远不触发。
        raw_conf = body.get("confidence")
        confidence = float(raw_conf) if isinstance(raw_conf, (int, float)) else 0.5

        return ProviderResult(
            text=text,
            confidence=confidence,
            provider=self.name,
            ms=int((time.perf_counter() - started) * 1000),
        )
