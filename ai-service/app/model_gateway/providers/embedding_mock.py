"""providers/embedding_mock.py — 确定性向量桩（默认 SEARCH_PROVIDER）

存在的理由与 ASR 的 mock 相同：**真模式链路 e2e 不该被供应商可用性阻塞**。
它必须满足两条纪律：
    1. 同文本永远同向量（无随机、无时钟参与）；
    2. 语义相近的文本有非零余弦 —— 否则「后端手写余弦」这条路径根本无从验收。
做法：中文 2-gram + 英文整词 → sha256 分槽（双哈希降碰撞）→ L2 归一化。
零第三方依赖，512 维固定输出。
"""

from __future__ import annotations

import hashlib
import math
import re
import time

from . import EmbeddingResult

# 与后端 search/vocab.ts 的停用词保持一致（只影响分槽，不影响契约）
_TOKEN_RE = re.compile(r"[a-z0-9]+|[\u4e00-\u9fff]+")
_STOPWORDS = {"找", "一下", "帮我", "的", "照片", "一张", "给我"}


def _tokens(text: str) -> list[str]:
    """中文 2-gram + 英文整词；停用词先剔除。"""
    normalized = text.lower()
    for word in _STOPWORDS:
        normalized = normalized.replace(word, " ")
    out: list[str] = []
    for seg in _TOKEN_RE.findall(normalized):
        if re.fullmatch(r"[a-z0-9]+", seg):
            out.append(seg)
            continue
        chars = list(seg)
        if len(chars) == 1:
            out.append(chars[0])
        else:
            out.extend(chars[i] + chars[i + 1] for i in range(len(chars) - 1))
    return out


class MockEmbeddingProvider:
    """进程内向量化桩。name 与响应 provider 字段同源。"""

    name = "mock"

    def __init__(self, dim: int = 512) -> None:
        self._dim = dim

    async def embed(self, text: str, timeout_s: float) -> EmbeddingResult:
        started = time.perf_counter()
        vec = [0.0] * self._dim
        for token in _tokens(text):
            h = hashlib.sha256(token.encode("utf-8")).digest()
            idx1 = int.from_bytes(h[0:4], "big") % self._dim
            sign = 1.0 if h[4] & 1 else -1.0
            vec[idx1] += sign
            idx2 = int.from_bytes(h[4:8], "big") % self._dim
            if idx2 != idx1:
                vec[idx2] += sign * 0.5

        norm = math.sqrt(sum(v * v for v in vec))
        if norm > 0:
            vec = [v / norm for v in vec]
        # 空文本返回全零向量；service 层会先拦（400 INVALID_TEXT），这里是防御
        return EmbeddingResult(
            vector=vec,
            provider=self.name,
            ms=int((time.perf_counter() - started) * 1000),
        )
