"""caption/service.py — base64 解码 → 尺寸复核 → gateway → 结果归一

**不打图像与文字日志**：本模块不调用 logger。caption / tags 是家庭私事，
它们的任何片段都不许进 stdout / stderr；只把计数留给后端 worker 去记。

尺寸复核是第二道闸门（第一道是后端 worker 的 guardL0）：能解析出 JPEG 尺寸且
长边 > 1024 就 400 INVALID_IMAGE，绝不在这里缩放或重编码。解析不出尺寸时放行，
信任上游已在出网前断言过（未来换容器格式也不该在这里误杀）。
"""

from __future__ import annotations

import base64
import binascii

from ..errors import ApiError
from ..model_gateway.providers import CaptionResult
from ..model_gateway.vlm_client import VlmGateway
from .schemas import CaptionRequest, CaptionResponse

MAX_IMAGE_EDGE = 1024
MAX_TAGS = 12

# JPEG SOF markers（不含 DHT/DAC 等无关段）
_SOF_MARKERS = {
    0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7, 0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF,
}


def _jpeg_size(data: bytes) -> tuple[int, int] | None:
    """从 JPEG 字节里读出 (宽, 高)；不是 JPEG / 结构不完整时返回 None。"""
    if len(data) < 4 or data[0:2] != b"\xff\xd8":
        return None
    i = 2
    while i + 4 <= len(data):
        if data[i] != 0xFF:
            i += 1
            continue
        while i < len(data) and data[i] == 0xFF:
            i += 1
        if i >= len(data):
            return None
        marker = data[i]
        i += 1
        if marker == 0xD8 or marker == 0xD9 or 0xD0 <= marker <= 0xD7:
            continue  # SOI / EOI / RSTn 没有长度字段
        if i + 2 > len(data):
            return None
        seg_len = int.from_bytes(data[i : i + 2], "big")
        if seg_len < 2 or i + seg_len > len(data):
            return None
        if marker in _SOF_MARKERS and seg_len >= 7:
            height = int.from_bytes(data[i + 3 : i + 5], "big")
            width = int.from_bytes(data[i + 5 : i + 7], "big")
            return width, height
        i += seg_len
    return None


class CaptionService:
    """一次图片描述请求的编排。无状态，可并发。"""

    def __init__(self, gateway: VlmGateway) -> None:
        self._gateway = gateway

    async def describe(self, req: CaptionRequest) -> CaptionResponse:
        """描述一份 L0 图片字节。

        Raises:
            ApiError: 400 INVALID_IMAGE / 502 CIRCUIT_OPEN|UPSTREAM_ERROR /
                      504 UPSTREAM_TIMEOUT
        """
        raw = self._validate_image(req.image_b64)
        result: CaptionResult = await self._gateway.describe(
            raw, household_id=req.household_id
        )

        caption = (result.caption or "").strip()
        tags: list[str] = []
        seen: set[str] = set()
        # 防御性归一：真实供应商偶尔返回非字符串项，这里只做清洗，
        # 类型硬错误由后端 caption-client 转成 INVALID_VLM_OUTPUT 任务失败码。
        for item in result.tags or []:
            if not isinstance(item, str):
                continue
            tag = item.strip()
            if not tag or tag in seen:
                continue
            seen.add(tag)
            tags.append(tag)
            if len(tags) >= MAX_TAGS:
                break

        # ms 直接透传 provider 结果：mock 档端到端响应也应逐字节确定。
        return CaptionResponse(
            caption=caption,
            tags=tags,
            provider=result.provider,
            ms=max(0, int(result.ms)),
        )

    def _validate_image(self, b64: str) -> bytes:
        """解码并复核尺寸，失败即 400 INVALID_IMAGE。不打任何图像内容日志。"""
        if not b64:
            raise ApiError(400, "INVALID_IMAGE", "image_b64 为空")
        padded = b64 + "=" * (-len(b64) % 4)
        try:
            raw = base64.b64decode(padded, validate=True)
        except (binascii.Error, ValueError) as exc:
            raise ApiError(400, "INVALID_IMAGE", "image_b64 不是合法的 base64") from exc
        if not raw:
            raise ApiError(400, "INVALID_IMAGE", "image_b64 解出空字节")
        size = _jpeg_size(raw)
        if size and max(size) > MAX_IMAGE_EDGE:
            raise ApiError(400, "INVALID_IMAGE", "L0 图片长边超过 1024")
        return raw


def build_service(gateway: VlmGateway) -> CaptionService:
    """装配：gateway → service。router/main 只调用这一个函数。"""
    return CaptionService(gateway)
