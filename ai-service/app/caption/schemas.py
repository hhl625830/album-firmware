"""caption/schemas.py — /caption 的请求/响应形状

字段名与后端 `label/caption-client.ts` 逐字对齐：
    image_b64 / household_id / request_id → caption / tags / provider / ms
改任何一个键名，后端会在运行时静默拿到空标签（没有 KeyError 提示），
所以两侧都不做别名映射。

`household_id` 只用于审计/计量透传，**绝不下发给模型**；这里只做非空校验。
"""

from __future__ import annotations

from typing import Optional

from pydantic import BaseModel, Field


class CaptionRequest(BaseModel):
    """后端 → ai-service 的描述请求。image_b64 是 L0 JPEG 原字节，不含 data URI 前缀。"""

    image_b64: str = Field(..., min_length=1, description="L0 JPEG 字节的 base64")
    household_id: str = Field(..., min_length=1, description="审计字段，不下发模型")
    request_id: Optional[str] = None


class CaptionResponse(BaseModel):
    """ai-service → 后端的描述结果。空 caption + 空 tags 是合法的「没识别出内容」。"""

    caption: str
    tags: list[str]
    provider: str
    ms: int
