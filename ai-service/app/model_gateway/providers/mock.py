"""providers/mock.py — 确定性桩（默认供应商）

存在的理由不是「偷懒」，而是：**链路验收不该被供应商可用性阻塞**。
产品要验的是「喊一声 → 屏上出图」这条路径的形状，ASR 的准确率是另一件事
（PRD 待确认 Q1/方言能力）。用桩把 matched / not_found / 空文本三条分支跑通，
换真供应商时只改 .env 三行。

确定性：同一个 `mock_text` 永远得到同一个 `text`。不做随机扰动 —— 随机会让
e2e 偶发红灯，而偶发红灯最后总是被手动重跑掩盖掉。
"""

from __future__ import annotations

import time
from typing import Optional

from . import ProviderResult

DEFAULT_TEXT = "找一下去年在海边拍的照片"


class MockProvider:
    """进程内识别桩。`mock_text` 为 None 时给默认句；为空串时如实返回空串。"""

    name = "mock"

    def __init__(self, default_text: str = DEFAULT_TEXT) -> None:
        self._default_text = default_text

    async def transcribe(
        self,
        wav_bytes: bytes,
        language: str,
        timeout_s: float,
        mock_text: Optional[str] = None,
    ) -> ProviderResult:
        started = time.perf_counter()
        # 注意用 `is None` 而不是真值判断：空串是**合法输入**（表示用户没说话），
        # 用 `mock_text or DEFAULT` 会把「没说话」变成「说了默认那句」，e2e 就永远绿。
        text = self._default_text if mock_text is None else mock_text
        ms = int((time.perf_counter() - started) * 1000)
        return ProviderResult(
            text=text,
            # 空文本给 0 置信度：让「空但置信度 0.95」这种自相矛盾的组合在日志里直接可见
            confidence=0.95 if text else 0.0,
            provider=self.name,
            ms=ms,
        )
