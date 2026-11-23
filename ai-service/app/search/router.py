"""search/router.py — `POST /search/query`（内部口，只由 backend 调用）

无鉴权的理由与 asr/router.py 相同：跑在私网、不含任何用户凭据
（household_id 是后端派生的计量键）。真正边界是「ai-service 不暴露公网」。
单例范式照抄 asr/router.py：gateway 持有熔断与计量状态，不能每请求重建。
"""

from __future__ import annotations

from fastapi import APIRouter

from ..config import SearchSettings, search_settings as default_settings
from .schemas import SearchQueryRequest, SearchQueryResponse
from .service import SearchService, build_service

router = APIRouter(tags=["search"])

_service: SearchService | None = None


def get_service() -> SearchService:
    """惰性装配。测试可用 `set_service()` 注入指定 gateway 的实例。"""
    global _service
    if _service is None:
        _service = build_service(default_settings)
    return _service


def set_service(service: SearchService | None) -> None:
    """替换单例（仅测试/自检用）。传 None 表示下次调用重新装配。"""
    global _service
    _service = service


def reset_service(cfg: SearchSettings | None = None) -> SearchService:
    """按给定配置重建（测试用：换一套熔断/计量参数而不重新 import 模块）。"""
    global _service
    _service = build_service(cfg or default_settings)
    return _service


@router.post("/search/query", response_model=SearchQueryResponse)
async def query_vector(req: SearchQueryRequest) -> SearchQueryResponse:
    """文本 → 512 维 query 向量。"""
    return await get_service().embed(req)
