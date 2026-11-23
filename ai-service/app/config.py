"""config.py — 全部配置来自环境变量（12-Factor；容器与本地同一份代码）。

**默认 ASR_PROVIDER=mock**：供应商尚未选定，本期用进程内桩把全链路跑通。
切真供应商只改三行 .env（ASR_PROVIDER / ASR_BASE_URL / ASR_API_KEY + ASR_MODEL），
代码零改动 —— 这是「不要写死接口版本、不要堵住未来」的具体形式。

超时/熔断/计量的**默认值不在这里**：它们的唯一来源是
`app/model_gateway/config.py`（那些数字只在 gateway 内有解释）。本文件只负责
「读环境变量，缺省时用 gateway 的默认值」。
"""

from __future__ import annotations

import os
from dataclasses import dataclass

from .model_gateway import config as gw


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
class Settings:
    """进程级配置快照。不可变：运行中改同一个对象的字段会让两个请求看到不同配置。"""

    # ---- 供应商选择 ----
    provider: str = "mock"          # mock | openai_compat
    fallback_provider: str = ""     # 可选：主供应商失败后的备用（同名字集）
    language: str = "zh"

    # ---- 单次调用预算（默认值来自 gateway 配置）----
    timeout_ms: int = gw.DEFAULT_TIMEOUT_MS
    retry_delay_ms: int = gw.DEFAULT_RETRY_DELAY_MS
    max_attempts: int = gw.DEFAULT_MAX_ATTEMPTS

    # ---- 熔断 ----
    circuit_fail_threshold: int = gw.DEFAULT_CIRCUIT_FAIL_THRESHOLD
    circuit_window_ms: int = gw.DEFAULT_CIRCUIT_WINDOW_MS
    circuit_open_ms: int = gw.DEFAULT_CIRCUIT_OPEN_MS

    # ---- 计量（按 household，方案 §5.4：语音比图片更容易被滥用）----
    metering_window_ms: int = gw.DEFAULT_METERING_WINDOW_MS
    metering_window_calls: int = gw.DEFAULT_METERING_WINDOW_CALLS
    daily_audio_budget_ms: int = gw.DEFAULT_DAILY_AUDIO_BUDGET_MS

    # ---- 音频契约（与后端 voice-audio.ts 同一组值；见 asr/wav.py 的说明）----
    max_audio_bytes: int = 327_680
    min_audio_ms: int = 200
    max_audio_ms: int = 10_500
    # 「设备报的 X-Audio-Ms」与「data 块算出的时长」允许的偏差（毫秒）。
    # 只用于日志判定，不据此拒绝请求：前者可能已扣除首尾静音。
    max_skew_ms: int = 2_000

    # ---- 真供应商（openai_compat）----
    base_url: str = ""
    api_key: str = ""
    model: str = gw.DEFAULT_MODEL

    @property
    def providers(self) -> list[str]:
        """按优先级排列的供应商名。"""
        names = [self.provider or "mock"]
        if self.fallback_provider and self.fallback_provider != self.provider:
            names.append(self.fallback_provider)
        return names


def load_settings() -> Settings:
    """从环境变量读一次。每次调用都重新读 —— 便于测试改完 env 后重建。"""
    return Settings(
        provider=(os.environ.get("ASR_PROVIDER") or "mock").strip().lower(),
        fallback_provider=(os.environ.get("ASR_FALLBACK_PROVIDER") or "").strip().lower(),
        language=(os.environ.get("ASR_LANGUAGE") or "zh").strip() or "zh",
        timeout_ms=_int("ASR_TIMEOUT_MS", gw.DEFAULT_TIMEOUT_MS),
        retry_delay_ms=_int("ASR_RETRY_DELAY_MS", gw.DEFAULT_RETRY_DELAY_MS),
        max_attempts=_int("ASR_MAX_ATTEMPTS", gw.DEFAULT_MAX_ATTEMPTS),
        circuit_fail_threshold=_int("ASR_CIRCUIT_FAIL_THRESHOLD", gw.DEFAULT_CIRCUIT_FAIL_THRESHOLD),
        circuit_window_ms=_int("ASR_CIRCUIT_WINDOW_MS", gw.DEFAULT_CIRCUIT_WINDOW_MS),
        circuit_open_ms=_int("ASR_CIRCUIT_OPEN_MS", gw.DEFAULT_CIRCUIT_OPEN_MS),
        metering_window_ms=_int("ASR_METERING_WINDOW_MS", gw.DEFAULT_METERING_WINDOW_MS),
        metering_window_calls=_int("ASR_METERING_WINDOW_CALLS", gw.DEFAULT_METERING_WINDOW_CALLS),
        daily_audio_budget_ms=_int("ASR_DAILY_AUDIO_BUDGET_MS", gw.DEFAULT_DAILY_AUDIO_BUDGET_MS),
        max_audio_bytes=_int("ASR_MAX_AUDIO_BYTES", 327_680),
        min_audio_ms=_int("ASR_MIN_AUDIO_MS", 200),
        max_audio_ms=_int("ASR_MAX_AUDIO_MS", 10_500),
        max_skew_ms=_int("ASR_MAX_SKEW_MS", 2_000),
        base_url=(os.environ.get("ASR_BASE_URL") or "").strip(),
        api_key=(os.environ.get("ASR_API_KEY") or "").strip(),
        model=(os.environ.get("ASR_MODEL") or gw.DEFAULT_MODEL).strip() or gw.DEFAULT_MODEL,
    )


# 进程级单例：main.py 装配时用它。
settings = load_settings()


# ==================== 语义检索 向量化配置（本次新增）====================
# ASR 的 Settings 一个字段都不动；这里另起一个 frozen dataclass + 单例，
# 与 embedding_client.py / search/ 包共用。默认值仍唯一来源于 model_gateway/config.py。

DEFAULT_EMBED_DIM = 512
DEFAULT_EMBED_MODEL = "text-embedding-v3"


@dataclass(frozen=True)
class SearchSettings:
    """向量化配置快照。provider 名非法 / openai_compat 缺凭据 → load 时抛，启动即失败。"""

    provider: str = "mock"
    fallback_provider: str = ""
    embed_dim: int = DEFAULT_EMBED_DIM
    base_url: str = ""
    api_key: str = ""
    model: str = DEFAULT_EMBED_MODEL

    timeout_ms: int = gw.DEFAULT_TIMEOUT_MS
    retry_delay_ms: int = gw.DEFAULT_RETRY_DELAY_MS
    max_attempts: int = gw.DEFAULT_MAX_ATTEMPTS

    circuit_fail_threshold: int = gw.DEFAULT_CIRCUIT_FAIL_THRESHOLD
    circuit_window_ms: int = gw.DEFAULT_CIRCUIT_WINDOW_MS
    circuit_open_ms: int = gw.DEFAULT_CIRCUIT_OPEN_MS

    metering_window_ms: int = gw.DEFAULT_METERING_WINDOW_MS
    metering_window_calls: int = gw.DEFAULT_METERING_WINDOW_CALLS

    @property
    def providers(self) -> list[str]:
        names = [self.provider or "mock"]
        if self.fallback_provider and self.fallback_provider != self.provider:
            names.append(self.fallback_provider)
        return names


def load_search_settings() -> SearchSettings:
    """每次调用重新读 env（便于测试改完 env 后重建）。名字拼错不静默跳过。"""
    provider = (os.environ.get("SEARCH_PROVIDER") or "mock").strip().lower()
    fallback = (os.environ.get("SEARCH_FALLBACK_PROVIDER") or "").strip().lower()
    for name in (provider, fallback):
        if name and name not in gw.PROVIDER_NAMES:
            raise RuntimeError(f"未知的 SEARCH_PROVIDER：{name}（可选：{', '.join(gw.PROVIDER_NAMES)}）")

    base_url = (os.environ.get("SEARCH_BASE_URL") or "").strip()
    api_key = (os.environ.get("SEARCH_API_KEY") or "").strip()
    needs_http = "openai_compat" in (provider, fallback)
    if needs_http and (not base_url or not api_key):
        raise RuntimeError("SEARCH_PROVIDER=openai_compat 需要 SEARCH_BASE_URL 与 SEARCH_API_KEY")

    return SearchSettings(
        provider=provider,
        fallback_provider=fallback,
        embed_dim=_int("EMBED_DIM", DEFAULT_EMBED_DIM),
        base_url=base_url,
        api_key=api_key,
        model=(os.environ.get("SEARCH_MODEL") or DEFAULT_EMBED_MODEL).strip() or DEFAULT_EMBED_MODEL,
        timeout_ms=_int("SEARCH_TIMEOUT_MS", gw.DEFAULT_TIMEOUT_MS),
        retry_delay_ms=_int("SEARCH_RETRY_DELAY_MS", gw.DEFAULT_RETRY_DELAY_MS),
        max_attempts=_int("SEARCH_MAX_ATTEMPTS", gw.DEFAULT_MAX_ATTEMPTS),
        circuit_fail_threshold=_int("SEARCH_CIRCUIT_FAIL_THRESHOLD", gw.DEFAULT_CIRCUIT_FAIL_THRESHOLD),
        circuit_window_ms=_int("SEARCH_CIRCUIT_WINDOW_MS", gw.DEFAULT_CIRCUIT_WINDOW_MS),
        circuit_open_ms=_int("SEARCH_CIRCUIT_OPEN_MS", gw.DEFAULT_CIRCUIT_OPEN_MS),
        metering_window_ms=_int("SEARCH_METERING_WINDOW_MS", gw.DEFAULT_METERING_WINDOW_MS),
        metering_window_calls=_int("SEARCH_METERING_WINDOW_CALLS", gw.DEFAULT_METERING_WINDOW_CALLS),
    )


# 进程级单例：search/router.py 与 main.py 用它。
search_settings = load_search_settings()
