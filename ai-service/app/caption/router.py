"""caption/router.py — `POST /caption`（内部接口，只由后端 worker 调用）

与 /asr/* 同形：无鉴权（私网 + 不含用户凭据），错误体由 main.py 的 ApiError
处理器统一成 `{code, message}`。gateway 进程级单例（熔断状态不能每请求重建），
测试用 set_service / reset_service 注入编排过的桩。
"""

from __future__ import annotations

from fastapi import APIRouter

from ..model_gateway.vlm_client import VlmGateway, build_gateway
from .config import CaptionSettings, caption_settings
from .schemas import CaptionRequest, CaptionResponse
from .service import CaptionService, build_service

router = APIRouter(tags=["caption"])

_service: CaptionService | None = None


def get_service() -> CaptionService:
    """惰性装配。测试可用 set_service() 注入指定 gateway 的实例。"""
    global _service
    if _service is None:
        _service = build_service(build_gateway(caption_settings))
    return _service


def set_service(service: CaptionService | None) -> None:
    """替换单例（仅测试/自检用）。传 None 表示下次调用重新装配。"""
    global _service
    _service = service


def reset_service(settings: CaptionSettings | None = None) -> CaptionService:
    """按给定配置重建（测试用：换一套熔断参数而不重新 import 模块）。"""
    global _service
    gateway: VlmGateway = build_gateway(settings or caption_settings)
    _service = build_service(gateway)
    return _service


@router.post("/caption", response_model=CaptionResponse)
async def post_caption(req: CaptionRequest) -> CaptionResponse:
    """L0 字节 → {caption, tags}。空 caption + 空 tags 是合法的「没识别出内容」。"""
    return await get_service().describe(req)
