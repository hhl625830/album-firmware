"""pytest 公共夹具

只放「造字节 / 造桩」的纯工具：WAV 生成器必须在测试里手写，而不是引入第三方库。
理由同 backend/test/e2e.mjs：这段字节能被逐字段断言，一旦有人改了位深/声道数，
测试会立刻红；用库生成则会悄悄跟着库的默认值变。

T05 追加：EmbeddingProvider 的可编排桩。向量链路的 429/502/504、重试、熔断
都不该依赖真供应商，也不该 sleep 到 2.5s —— 桩按调用序列返回即可。
"""

from __future__ import annotations

import struct
from typing import Any

from app.model_gateway.providers import EmbeddingResult, EmbedError


def make_wav(duration_ms: int = 800, *, sample_rate: int = 16_000, channels: int = 1, bits: int = 16) -> bytes:
    """造一段静音 PCM 的合规 WAV（默认 16k / 16bit / mono / 800ms）。"""
    block_align = channels * bits // 8
    pcm_bytes = int(sample_rate * block_align * duration_ms / 1000)
    header = b"RIFF" + struct.pack("<I", 36 + pcm_bytes) + b"WAVE"
    header += b"fmt " + struct.pack(
        "<IHHIIHH", 16, 1, channels, sample_rate, sample_rate * block_align, block_align, bits
    )
    header += b"data" + struct.pack("<I", pcm_bytes)
    return header + b"\x00" * pcm_bytes


def embedding_result(dim: int = 512, provider: str = "stub", vector: list[float] | None = None) -> EmbeddingResult:
    """造一个确定性的向量结果（默认第 0 维为 1，其余为 0，L2 范数 1）。"""
    vec = vector if vector is not None else [1.0] + [0.0] * (dim - 1)
    return EmbeddingResult(vec, provider, 1)


class ScriptedEmbeddingProvider:
    """按调用序列返回 EmbeddingResult 或抛 EmbedError 的供应商桩。

    outcomes 用完后重复最后一项，便于「一直失败」的场景不必写 N 份。
    ``calls`` 记录实际调用次数，用来断言「超时不重试」「5xx 只重试一次」。
    """

    def __init__(self, outcomes: list[Any], name: str = "stub") -> None:
        self.name = name
        self.outcomes = list(outcomes)
        self.calls = 0

    async def embed(self, text: str, timeout_s: float) -> EmbeddingResult:
        index = min(self.calls, len(self.outcomes) - 1)
        self.calls += 1
        outcome = self.outcomes[index]
        if isinstance(outcome, BaseException):
            raise outcome
        return outcome
