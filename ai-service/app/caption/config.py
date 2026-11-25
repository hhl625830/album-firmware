"""caption/config.py — VLM 图片描述域的独立配置

**与 ASR / Embedding 完全平行且独立**：不读 ASR_* / SEARCH_*，不实例化 Metering
（VLM 是异步后台，音频毫秒预算语义不适用）。默认值来自设计 §4.2。

`caption_settings` 在 **import 期**解析：provider 名字拼错、openai_compat 缺凭据
都会抛 RuntimeError → uvicorn 起不来（P0-1「不静默跑桩」）。测试要改 env 后重建，
请直接调用 `load_caption_settings()`，不要用这个进程级单例。
"""

from __future__ import annotations

import os
from dataclasses import dataclass

VLM_PROVIDER_NAMES = ("mock", "openai_compat")

DEFAULT_VLM_TIMEOUT_MS = 8000
DEFAULT_VLM_RETRY_DELAY_MS = 200
DEFAULT_VLM_MAX_ATTEMPTS = 2
DEFAULT_VLM_CIRCUIT_FAIL_THRESHOLD = 5
DEFAULT_VLM_CIRCUIT_WINDOW_MS = 30_000
DEFAULT_VLM_CIRCUIT_OPEN_MS = 30_000
DEFAULT_VLM_MODEL = "vision-latest"


def _int(name: str, default: int) -> int:
    raw = os.environ.get(name)
    if raw is None or raw == "":
        return default
    try:
        value = int(raw)
    except ValueError:
        return default
    return value if value > 0 else default


@dataclass(frozen=True)
class CaptionSettings:
    """VLM 配置快照。不可变：运行中改字段会让两个请求看到不同供应商。"""

    provider: str = "mock"
    fallback_provider: str = ""
    base_url: str = ""
    api_key: str = ""
    model: str = DEFAULT_VLM_MODEL
    timeout_ms: int = DEFAULT_VLM_TIMEOUT_MS
    retry_delay_ms: int = DEFAULT_VLM_RETRY_DELAY_MS
    max_attempts: int = DEFAULT_VLM_MAX_ATTEMPTS
    circuit_fail_threshold: int = DEFAULT_VLM_CIRCUIT_FAIL_THRESHOLD
    circuit_window_ms: int = DEFAULT_VLM_CIRCUIT_WINDOW_MS
    circuit_open_ms: int = DEFAULT_VLM_CIRCUIT_OPEN_MS

    @property
    def providers(self) -> list[str]:
        names = [self.provider or "mock"]
        if self.fallback_provider and self.fallback_provider != self.provider:
            names.append(self.fallback_provider)
        return names


def load_caption_settings() -> CaptionSettings:
    """每次调用重新读 env；未知 provider / 缺凭据立即抛错（启动即失败）。"""
    provider = (os.environ.get("VLM_PROVIDER") or "mock").strip().lower()
    fallback = (os.environ.get("VLM_FALLBACK_PROVIDER") or "").strip().lower()
    for name in (provider, fallback):
        if name and name not in VLM_PROVIDER_NAMES:
            raise RuntimeError(
                f"未知的 VLM_PROVIDER：{name}（可选：{', '.join(VLM_PROVIDER_NAMES)}）"
            )

    base_url = (os.environ.get("VLM_BASE_URL") or "").strip()
    api_key = (os.environ.get("VLM_API_KEY") or "").strip()
    if "openai_compat" in (provider, fallback) and (not base_url or not api_key):
        raise RuntimeError("VLM_PROVIDER=openai_compat 需要 VLM_BASE_URL 与 VLM_API_KEY")

    return CaptionSettings(
        provider=provider,
        fallback_provider=fallback,
        base_url=base_url,
        api_key=api_key,
        model=(os.environ.get("VLM_MODEL") or DEFAULT_VLM_MODEL).strip() or DEFAULT_VLM_MODEL,
        timeout_ms=_int("VLM_TIMEOUT_MS", DEFAULT_VLM_TIMEOUT_MS),
        retry_delay_ms=_int("VLM_RETRY_DELAY_MS", DEFAULT_VLM_RETRY_DELAY_MS),
        max_attempts=_int("VLM_MAX_ATTEMPTS", DEFAULT_VLM_MAX_ATTEMPTS),
        circuit_fail_threshold=_int(
            "VLM_CIRCUIT_FAIL_THRESHOLD", DEFAULT_VLM_CIRCUIT_FAIL_THRESHOLD
        ),
        circuit_window_ms=_int("VLM_CIRCUIT_WINDOW_MS", DEFAULT_VLM_CIRCUIT_WINDOW_MS),
        circuit_open_ms=_int("VLM_CIRCUIT_OPEN_MS", DEFAULT_VLM_CIRCUIT_OPEN_MS),
    )


# 进程级单例：main.py 与 caption/router.py 用它。
# import 期解析 = 拼错环境变量时服务根本起不来。
caption_settings = load_caption_settings()
