"""providers/vlm_mock.py — 确定性图片描述桩（默认 VLM_PROVIDER）

必须满足两条纪律（设计 §5）：
    1. 同一份 L0 字节 → 逐字节相同的 caption/tags（含 ms 也固定，不读时钟）；
    2. 产出是可用于词面检索的普通中文词，不承担相关性评测（那是 P1-4 的事）。
零出网、零第三方依赖：sha256 分槽映射到固定词表。
"""

from __future__ import annotations

import hashlib

from . import CaptionResult

# 只用于 mock 的词面命中，不写死任何厂商/模型名。
_WORDS = (
    "海边",
    "落日",
    "沙滩",
    "秋千",
    "蒲公英",
    "后院",
    "儿童",
    "小猫",
    "火箭",
    "山间",
    "花园",
    "天空",
    "蛋糕",
    "窗台",
    "雨伞",
    "自行车",
)
_WORD_COUNT = len(_WORDS)


class MockVlmProvider:
    """进程内图片描述桩。name 与响应 provider 字段同源。"""

    name = "mock"

    async def describe(self, image_bytes: bytes, timeout_s: float) -> CaptionResult:
        digest = hashlib.sha256(image_bytes).digest()
        i0 = digest[0] % _WORD_COUNT
        i1 = digest[1] % _WORD_COUNT
        i2 = digest[2] % _WORD_COUNT
        # 三个位置若撞词就顺延取下一个，保证 caption 读起来不是叠词
        if i1 == i0:
            i1 = (i1 + 1) % _WORD_COUNT
        if i2 == i0 or i2 == i1:
            i2 = (i2 + 2) % _WORD_COUNT

        caption = f"{_WORDS[i0]} {_WORDS[i1]} {_WORDS[i2]}"
        tags = [_WORDS[i0], _WORDS[i1]]
        # ms 固定：同一字节两次调用必须逐字节相同，不能掺 perf_counter。
        return CaptionResult(caption=caption, tags=tags, provider=self.name, ms=1)
