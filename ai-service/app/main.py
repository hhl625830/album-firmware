"""main.py — FastAPI 应用入口

    uvicorn app.main:app --host 0.0.0.0 --port 8100

`/healthz` 必须回答两件事：进程活着、**当前用的是哪个供应商**。
第二件尤其重要 —— 生产上最常见的事故是「以为在跑真供应商，其实 ASR_PROVIDER
还是 mock」，而它在业务指标上完全看不出来（识别结果永远是那句默认文本）。

用 lifespan 而不是 `@app.on_event("startup")`：后者在 FastAPI 0.115 起已废弃，
会在每次启动时打一条 DeprecationWarning —— 一条「已知的日志噪音」等于训练所有人
忽略日志，而这正是最贵的那种技术债。
"""

from __future__ import annotations

import logging
from contextlib import asynccontextmanager
from typing import AsyncIterator

from fastapi import FastAPI, Request
from fastapi.responses import JSONResponse

from .asr.router import router as asr_router
from .caption.config import caption_settings  # import 期校验：拼错 provider 服务起不来
from .caption.router import router as caption_router
from .config import search_settings, settings
from .errors import ApiError
from .search.router import router as search_router

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s %(message)s")
logger = logging.getLogger("ai-service")


@asynccontextmanager
async def lifespan(_: FastAPI) -> AsyncIterator[None]:
    """启动日志：把「用什么供应商」写清楚。

    启动时**不做**「预连供应商」的自检：供应商挂掉不该阻止本服务启动 ——
    本服务还要能返回 502，让后端优雅降级成「没听清」而不是整条链路 500。
    """
    logger.info(
        "asr_ready provider=%s fallback=%s timeout_ms=%d model=%s",
        settings.provider,
        settings.fallback_provider or "-",
        settings.timeout_ms,
        settings.model,
    )
    if settings.provider == "mock":
        logger.warning("asr_mock_mode 生产环境必须设置 ASR_PROVIDER=openai_compat")
    logger.info(
        "search_ready provider=%s embed_dim=%d model=%s",
        search_settings.provider,
        search_settings.embed_dim,
        search_settings.model if search_settings.provider == "openai_compat" else "hash-mock",
    )
    if search_settings.provider == "mock":
        logger.warning("search_mock_mode 生产环境必须设置 SEARCH_PROVIDER=openai_compat")
    logger.info(
        "caption_ready provider=%s fallback=%s timeout_ms=%d model=%s",
        caption_settings.provider,
        caption_settings.fallback_provider or "-",
        caption_settings.timeout_ms,
        caption_settings.model if caption_settings.provider == "openai_compat" else "hash-mock",
    )
    if caption_settings.provider == "mock":
        logger.warning("caption_mock_mode 生产环境必须设置 VLM_PROVIDER=openai_compat")
    yield


app = FastAPI(title="album ai-service", version="0.2.0", lifespan=lifespan)

app.include_router(asr_router)
app.include_router(search_router)
app.include_router(caption_router)


@app.exception_handler(ApiError)
async def api_error_handler(_: Request, exc: ApiError) -> JSONResponse:
    """把 ApiError 转成设计约定的 `{code, message}`（不是 FastAPI 的 `{"detail":...}`）。

    code 由 raise 处决定：INVALID_AUDIO / TOO_LONG / QUOTA_EXCEEDED /
    CIRCUIT_OPEN / UPSTREAM_TIMEOUT / UPSTREAM_ERROR。
    """
    body: dict[str, object] = {"code": exc.code, "message": exc.message}
    return JSONResponse(status_code=exc.status_code, content=body)


@app.get("/healthz")
async def healthz() -> dict[str, object]:
    return {
        "ok": True,
        "service": "ai-service",
        "provider": settings.provider,
        "providers": settings.providers,
        "model": settings.model if settings.provider == "openai_compat" else "mock",
        "timeout_ms": settings.timeout_ms,
        "search_provider": search_settings.provider,
        "embed_dim": search_settings.embed_dim,
        "caption_provider": caption_settings.provider,
    }
