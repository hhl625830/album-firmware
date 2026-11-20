"""asr/schemas.py — 请求/响应 schema（字段与设计 §4.7 一字不差）。

字段名必须与后端 `asr-client.ts` 发送/读取的键完全一致：
    audio_b64 / sample_rate / format / language / household_id / request_id / mock_text
    → text / confidence / provider / ms
改这里任何一个名字，后端会在运行时拿到 KeyError 级别的静默失败（少一个字段
就是「永远识别为空」），所以两侧都不做别名映射。
"""

from __future__ import annotations

from typing import Literal, Optional

from pydantic import BaseModel, Field


class TranscribeRequest(BaseModel):
    """后端 → ai-service 的识别请求。"""

    audio_b64: str = Field(..., description="WAV 字节的 base64（≤427KB JSON）")
    sample_rate: int = 16_000
    format: Literal["wav"] = "wav"
    language: str = "zh"
    household_id: str = Field(..., description="计量与预算熔断的分片键")
    request_id: Optional[str] = None
    # 仅 ASR_PROVIDER=mock 时使用：让 e2e 能指定"识别结果"，从而覆盖 matched /
    # not_found / 空文本三条分支而不必准备真实录音
    mock_text: Optional[str] = None


class TranscribeResponse(BaseModel):
    """ai-service → 后端的识别结果。

    `text` 为空串表示「没识别出内容」（用户没说话 / 环境太吵）。这个子域不返回
    `status`：空与非空就是全部信息，多一个枚举会让后端的两处判定漂移。
    """

    text: str
    confidence: float
    provider: str
    ms: int
