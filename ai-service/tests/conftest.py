"""pytest 公共夹具

只放「造字节」的纯函数：WAV 生成器必须在测试里手写，而不是引入第三方库。
理由同 backend/test/e2e.mjs：这段字节能被逐字段断言，一旦有人改了位深/声道数，
测试会立刻红；用库生成则会悄悄跟着库的默认值变。
"""

from __future__ import annotations

import struct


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
