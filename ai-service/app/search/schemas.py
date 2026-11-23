"""search/schemas.py — 请求/响应 schema（字段与架构 §3.3 一字不差）

字段名必须与后端 `embedding-client.ts` 发送/读取的键完全一致：
    text / household_id / request_id / top_k  →  vector / dim / provider / ms
两侧都不做别名映射 —— 少一个字段在运行时就是「永远拿到空向量」这种静默失败。
"""

from __future__ import annotations

from typing import Optional

from pydantic import BaseModel, Field


class SearchQueryRequest(BaseModel):
    """后端 → ai-service 的向量化请求。household_id 仅用于计量/审计，模型不可见。"""

    # 不在 schema 上加 min/max 约束：那会让空文本/超长先被 Pydantic 挡成
    # 422 {"detail":...}，绕过统一错误体。文本校验的唯一落点是 service.embed()
    # → ApiError(400, 'INVALID_TEXT')，与 ASR 的错误码形状一致。
    text: str = Field(..., description="待向量化的查询文本")
    household_id: str = Field(..., description="计量与预算熔断的分片键")
    request_id: Optional[str] = None
    top_k: int = Field(default=9, description="兼容后端契约；不在本服务使用")


class SearchQueryResponse(BaseModel):
    """ai-service → 后端的 query 向量。dim 恒等于 EMBED_DIM（默认 512）。"""

    vector: list[float]
    dim: int
    provider: str
    ms: int
