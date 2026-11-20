"""asr/service.py — b64 解码 → WAV 校验 → gateway → 空文本判定

**「文本去空白后 <2 字 → 空」的唯一落点在这里**（设计 T04 第 10 条）。
后端 voice.service.ts 也会判一次 —— 那不是重复，而是分工：
    这里判「要不要算作没听清」（省掉一次检索、也让日志里的 asr_empty 归因准确）；
    后端判「状态码与响应形状」（它才是对外契约的持有者）。
两处阈值都是 2，且都不许各自改成 3 或 1：一旦不一致，会出现「后端说 ok、
ai-service 说 empty」这种两个服务对同一段音频给出不同结论的状态。
"""

from __future__ import annotations

import base64
import binascii
import time

from ..config import Settings
from ..errors import ApiError
from ..model_gateway.client import ModelGateway, build_gateway
from .schemas import TranscribeRequest, TranscribeResponse
from .wav import WavError, parse_wav

# 「没听清」的字符阈值（与后端 voice.service.ts 的 countChars(...) < 2 对齐）
MIN_TEXT_CHARS = 2


class AsrService:
    """一次识别请求的编排。无状态，可并发。"""

    def __init__(self, gateway: ModelGateway, settings: Settings) -> None:
        self._gateway = gateway
        self._settings = settings

    async def transcribe(self, req: TranscribeRequest) -> TranscribeResponse:
        """识别一段 base64 WAV。

        Raises:
            ApiError: 400 INVALID_AUDIO / 400 TOO_LONG / 429 QUOTA_EXCEEDED /
                      502 CIRCUIT_OPEN / 502 UPSTREAM_ERROR / 504 UPSTREAM_TIMEOUT
        """
        started = time.perf_counter()

        raw = _decode_b64(req.audio_b64)
        try:
            info = parse_wav(
                raw,
                max_bytes=self._settings.max_audio_bytes,
                min_ms=self._settings.min_audio_ms,
                max_ms=self._settings.max_audio_ms,
            )
        except WavError as exc:
            # 400：这是「请求带的字节不对」，不是服务故障。
            # 重试同样的字节只会得到同样的结论，所以 code 要能一眼区分形状错误与时长超限。
            status = 400
            raise ApiError(status, exc.code, exc.message) from exc

        result = await self._gateway.transcribe(
            raw,
            household_id=req.household_id,
            request_id=req.request_id,
            audio_ms=info.duration_ms,
            mock_text=req.mock_text,
        )

        # 按码点判长度，不按字节：一个汉字是 3 字节，按字节判会把「好」当成 3 个字放行
        text = (result.text or "").strip()
        if len(text) < MIN_TEXT_CHARS:
            text = ""

        return TranscribeResponse(
            text=text,
            confidence=0.0 if not text else result.confidence,
            provider=result.provider,
            ms=max(result.ms, int((time.perf_counter() - started) * 1000)),
        )


def _decode_b64(data: str) -> bytes:
    """base64 解码，失败即 400 INVALID_AUDIO。

    容忍缺失的 padding（有些客户端会去掉 `=`）：按 4 的倍数补齐再解。
    不做 URL-safe 自动识别 —— 那会把一段**看起来像 base64 的垃圾**解成一堆字节，
    然后在 WAV 校验里报一个误导性的错误。
    """
    if not data:
        raise ApiError(400, "INVALID_AUDIO", "audio_b64 为空")
    padded = data + "=" * (-len(data) % 4)
    try:
        return base64.b64decode(padded, validate=True)
    except (binascii.Error, ValueError) as exc:
        raise ApiError(400, "INVALID_AUDIO", "audio_b64 不是合法的 base64") from exc


def build_service(settings: Settings) -> AsrService:
    """装配：配置 → gateway → service。main.py 只调用这一个函数。"""
    return AsrService(build_gateway(settings), settings)
