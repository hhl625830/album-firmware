"""providers/embedding_openai_compat.py — OpenAI 兼容 `/v1/embeddings` 适配器

本期 PRD Q1 已拍板：按兼容接口写死，厂商与维度由 .env 决定（EMBED_DIM=512）。
供应商响应必须给满 EMBED_DIM 维，否则判 5xx（宁可让后端降级，也不把半截向量喂进余弦）。
错误分类与 ASR 版一致：timeout 不重试、network/server 重试一次、client 不重试。
"""

from __future__ import annotations

import time

import httpx

from . import EmbedError, EmbeddingResult


class OpenAICompatEmbeddingProvider:
    """OpenAI 兼容向量端点。

    Args:
        base_url: 例如 ``https://api.example.com``（不带末尾斜杠，不带 /v1）
        api_key: Bearer 令牌
        model: 模型名
        dim: 期望维度（EMBED_DIM）；不符即 ProviderError('server')
    """

    def __init__(self, base_url: str, api_key: str, model: str, dim: int) -> None:
        self.name = "openai-compat"
        self._endpoint = base_url.rstrip("/") + "/v1/embeddings"
        self._api_key = api_key
        self._model = model
        self._dim = dim

    async def embed(self, text: str, timeout_s: float) -> EmbeddingResult:
        started = time.perf_counter()
        headers = {"authorization": f"Bearer {self._api_key}"}
        payload = {"model": self._model, "input": text}

        try:
            async with httpx.AsyncClient(timeout=timeout_s) as client:
                resp = await client.post(self._endpoint, json=payload, headers=headers)
        except httpx.TimeoutException as exc:
            raise EmbedError("timeout", f"供应商超时（{timeout_s}s）") from exc
        except httpx.HTTPError as exc:
            raise EmbedError("network", f"供应商连接失败：{exc}") from exc

        if resp.status_code >= 500:
            raise EmbedError("server", f"供应商 5xx：{resp.status_code}", resp.status_code)
        if resp.status_code >= 400:
            raise EmbedError(
                "client",
                f"供应商 4xx：{resp.status_code} {resp.text[:200]}",
                resp.status_code,
            )

        try:
            body = resp.json()
        except ValueError as exc:
            raise EmbedError("server", "供应商返回的不是 JSON") from exc

        data = body.get("data") if isinstance(body, dict) else None
        first = data[0] if isinstance(data, list) and data else None
        vector = first.get("embedding") if isinstance(first, dict) else None
        if not isinstance(vector, list) or len(vector) != self._dim:
            raise EmbedError(
                "server",
                f"向量维度不符：期望 {self._dim}，实际 {len(vector) if isinstance(vector, list) else 'N/A'}",
            )

        return EmbeddingResult(
            vector=[float(v) for v in vector],
            provider=self.name,
            ms=int((time.perf_counter() - started) * 1000),
        )
