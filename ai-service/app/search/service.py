"""search/service.py — 文本 → query 向量的编排

校验分两层：
    1. 输入层：空文本 / 超长 → 400 INVALID_TEXT（这是请求形状问题，重试无意义）；
    2. 输出层：供应商返回的维度必须等于 EMBED_DIM 且全为有限数，
       否则 502 UPSTREAM_ERROR —— 半截向量喂进余弦会给出看似正常的垃圾排序。
网关自身的 429/502/504 原样透传，不在这里二次包装（错误码与 ASR 同形）。
"""

from __future__ import annotations

import math
import time

from ..config import SearchSettings
from ..errors import ApiError
from ..model_gateway.embedding_client import EmbeddingGateway, build_embedding_gateway
from .schemas import SearchQueryRequest, SearchQueryResponse

# 与 SearchQueryRequest 的 Field(max_length) 一致；两处阈值必须相等，
# 否则 schema 放行的文本会在 service 里被拒（或反之），错误归因漂移。
MAX_TEXT_CHARS = 512


class SearchService:
    """一次向量化请求的编排。无状态，可并发。"""

    def __init__(self, gateway: EmbeddingGateway, settings: SearchSettings) -> None:
        self._gateway = gateway
        self._settings = settings

    async def embed(self, req: SearchQueryRequest) -> SearchQueryResponse:
        """向量化查询文本。

        Raises:
            ApiError: 400 INVALID_TEXT / 429 QUOTA_EXCEEDED / 502 CIRCUIT_OPEN /
                      502 UPSTREAM_ERROR / 504 UPSTREAM_TIMEOUT
        """
        started = time.perf_counter()
        text = (req.text or "").strip()
        if not text or len(text) > MAX_TEXT_CHARS:
            raise ApiError(400, "INVALID_TEXT", f"text 必须是 1..{MAX_TEXT_CHARS} 字符")

        result = await self._gateway.embed(text, req.household_id)

        if len(result.vector) != self._settings.embed_dim:
            raise ApiError(
                502,
                "UPSTREAM_ERROR",
                f"向量维度错误：期望 {self._settings.embed_dim}，实际 {len(result.vector)}",
            )
        if not all(math.isfinite(v) for v in result.vector):
            raise ApiError(502, "UPSTREAM_ERROR", "向量包含非有限数（NaN/Inf）")

        return SearchQueryResponse(
            vector=result.vector,
            dim=self._settings.embed_dim,
            provider=result.provider,
            ms=max(result.ms, int((time.perf_counter() - started) * 1000)),
        )


def build_service(settings: SearchSettings) -> SearchService:
    """装配：配置 → gateway → service。router 只调用这一个函数。"""
    return SearchService(build_embedding_gateway(settings), settings)
