"""asr/router.py — `POST /asr/transcribe`（内部接口，只由后端调用）

为什么这条路由没有鉴权：它跑在私网里、只由 backend 调用，且**不含任何用户凭据**
（household_id 是后端派生的）。给它加一层静态 token 只会多一个要轮换的密钥；
真正的边界是「ai-service 不暴露到公网」，那是 compose/网关的事。若将来要暴露，
在这里加 `Depends(verify_internal_token)`，不影响其它代码。
"""

from __future__ import annotations

from fastapi import APIRouter

from ..config import Settings, settings as default_settings
from .schemas import TranscribeRequest, TranscribeResponse
from .service import AsrService, build_service

router = APIRouter(tags=["asr"])

# 进程级单例：装配一次（gateway 里持有熔断与计量状态，不能每请求重建）
_service: AsrService | None = None


def get_service() -> AsrService:
    """惰性装配。测试可以用 `set_service()` 注入一个指定 gateway 的实例。"""
    global _service
    if _service is None:
        _service = build_service(default_settings)
    return _service


def set_service(service: AsrService | None) -> None:
    """替换单例（仅测试/自检用）。传 None 表示下次调用重新装配。"""
    global _service
    _service = service


def reset_service(cfg: Settings | None = None) -> AsrService:
    """按给定配置重建（测试用：换一套熔断/计量参数而不重新 import 模块）。"""
    global _service
    _service = build_service(cfg or default_settings)
    return _service


@router.post("/asr/transcribe", response_model=TranscribeResponse)
async def transcribe(req: TranscribeRequest) -> TranscribeResponse:
    """音频 → 文本。空文本（`text=""`）表示「没识别出内容」，不是错误。"""
    return await get_service().transcribe(req)
