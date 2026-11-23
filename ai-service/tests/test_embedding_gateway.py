"""test_embedding_gateway.py — EmbeddingGateway 出网纪律（QA / T05）

断言的是四条会在生产上烧钱/拖垮链路的纪律：
    1. 超时不重试（下游已排队，再发只会压得更深）；
    2. 连接错误 / 5xx 各重试 1 次（+退避），4xx 不重试；
    3. 熔断打开后快失败，不再打供应商；
    4. 按 household 分片计量，主备供应商可切换。
"""

from __future__ import annotations

import asyncio

import pytest

from app.config import SearchSettings, load_search_settings
from app.errors import ApiError
from app.model_gateway.embedding_client import (
    EmbeddingGateway,
    build_embedding_gateway,
    build_embedding_providers,
)
from app.model_gateway.metering import Metering
from app.model_gateway.providers import EmbedError
from tests.conftest import ScriptedEmbeddingProvider, embedding_result


def run(coro):
    return asyncio.run(coro)


def raises_code(code: str, fn):
    with pytest.raises(ApiError) as err:
        fn()
    assert err.value.code == code
    return err.value


# ---------------- 默认装配 ----------------


def test_mock_gateway_returns_dim_vector():
    gateway = build_embedding_gateway(load_search_settings())
    result = run(gateway.embed("找海边的照片", "test-household"))
    assert result.provider == "mock"
    assert len(result.vector) == 512


def test_build_providers_rejects_unknown_name():
    with pytest.raises(RuntimeError) as err:
        build_embedding_providers(SearchSettings(provider="not-a-provider"))
    assert "not-a-provider" in str(err.value)


def test_build_providers_openai_compat_needs_credentials():
    with pytest.raises(RuntimeError):
        build_embedding_providers(SearchSettings(provider="openai_compat", base_url="", api_key=""))


# ---------------- 超时 / 重试纪律 ----------------


def test_timeout_never_retries():
    stub = ScriptedEmbeddingProvider([EmbedError("timeout", "slow")])
    gw = EmbeddingGateway([stub], SearchSettings(max_attempts=2, retry_delay_ms=1))
    raises_code("UPSTREAM_TIMEOUT", lambda: run(gw.embed("x", "hh")))
    assert stub.calls == 1


def test_network_error_retries_exactly_once():
    stub = ScriptedEmbeddingProvider([EmbedError("network", "ECONNRESET"), embedding_result()])
    gw = EmbeddingGateway([stub], SearchSettings(max_attempts=2, retry_delay_ms=1))
    result = run(gw.embed("x", "hh"))
    assert result.provider == "stub"
    assert stub.calls == 2


def test_server_error_retries_exactly_once():
    stub = ScriptedEmbeddingProvider([EmbedError("server", "500", 500), embedding_result()])
    gw = EmbeddingGateway([stub], SearchSettings(max_attempts=2, retry_delay_ms=1))
    run(gw.embed("x", "hh"))
    assert stub.calls == 2


def test_client_error_is_not_retried():
    stub = ScriptedEmbeddingProvider([EmbedError("client", "400", 400)])
    gw = EmbeddingGateway([stub], SearchSettings(max_attempts=3, retry_delay_ms=1))
    raises_code("UPSTREAM_ERROR", lambda: run(gw.embed("x", "hh")))
    assert stub.calls == 1


def test_max_attempts_respected_when_always_failing():
    stub = ScriptedEmbeddingProvider([EmbedError("server", "500", 500)])
    gw = EmbeddingGateway([stub], SearchSettings(max_attempts=3, retry_delay_ms=1))
    raises_code("UPSTREAM_ERROR", lambda: run(gw.embed("x", "hh")))
    assert stub.calls == 3


# ---------------- 熔断 ----------------


def test_circuit_opens_and_fails_fast():
    cfg = SearchSettings(circuit_fail_threshold=2, max_attempts=1, retry_delay_ms=1)
    stub = ScriptedEmbeddingProvider([EmbedError("server", "500", 500)])
    gw = EmbeddingGateway([stub], cfg)

    raises_code("UPSTREAM_ERROR", lambda: run(gw.embed("x", "hh")))
    raises_code("UPSTREAM_ERROR", lambda: run(gw.embed("x", "hh")))
    assert gw.breaker.state == "open"
    before = stub.calls
    raises_code("CIRCUIT_OPEN", lambda: run(gw.embed("x", "hh")))
    assert stub.calls == before  # 熔断期间一次都不许打供应商


def test_success_resets_circuit():
    cfg = SearchSettings(circuit_fail_threshold=1, max_attempts=1, retry_delay_ms=1)
    # 第一次失败、第二次成功：桩必须给出两个 outcome，否则第二次仍按最后一项失败
    stub = ScriptedEmbeddingProvider([EmbedError("server", "500", 500), embedding_result()])
    gw = EmbeddingGateway([stub], cfg)
    raises_code("UPSTREAM_ERROR", lambda: run(gw.embed("x", "hh")))
    assert gw.breaker.state == "open"
    gw.breaker.on_success()
    assert gw.breaker.state == "closed"
    assert run(gw.embed("x", "hh")).provider == "stub"


# ---------------- 计量与分片 ----------------


def test_metering_is_per_household():
    cfg = SearchSettings(metering_window_calls=1)
    gw = EmbeddingGateway([ScriptedEmbeddingProvider([embedding_result()])], cfg)
    run(gw.embed("x", "hh-A"))
    raises_code("QUOTA_EXCEEDED", lambda: run(gw.embed("x", "hh-A")))
    assert run(gw.embed("x", "hh-B")).provider == "stub"


def test_success_charges_once(monkeypatch):
    """向量按「调用次数」计量（不是音频毫秒）：budget_left 应随成功调用线性下降。"""
    fixed_now = 1_000_000  # 钉死单调时钟，避免 charge(真实 now) 与断言用 now 跨「日」被清零
    monkeypatch.setattr("app.model_gateway.embedding_client._now_ms", lambda: fixed_now)
    metering = Metering(window_ms=60_000, window_calls=30, daily_audio_budget_ms=10)
    cfg = SearchSettings()
    gw = EmbeddingGateway([ScriptedEmbeddingProvider([embedding_result()])], cfg, metering=metering)
    left_before = metering.budget_left("hh-charge", fixed_now)
    run(gw.embed("x", "hh-charge"))
    left_after = metering.budget_left("hh-charge", fixed_now)
    assert left_before == 1.0
    assert left_after == 0.9


# ---------------- 主备切换 ----------------


def test_fallback_provider_takes_over_on_5xx():
    primary = ScriptedEmbeddingProvider([EmbedError("server", "500", 500)], name="primary")
    fallback = ScriptedEmbeddingProvider([embedding_result(provider="fallback")], name="fallback")
    gw = EmbeddingGateway([primary, fallback], SearchSettings(max_attempts=2, retry_delay_ms=1))
    result = run(gw.embed("x", "hh"))
    assert result.provider == "fallback"
    assert primary.calls == 2  # 主 5xx 重试一次后放弃
    assert fallback.calls == 1


def test_timeout_does_not_fail_over():
    """超时既不重试也不换供应商：换过去大概率同样超时，只把延迟翻倍。"""
    primary = ScriptedEmbeddingProvider([EmbedError("timeout", "slow")], name="primary")
    fallback = ScriptedEmbeddingProvider([embedding_result(provider="fallback")], name="fallback")
    gw = EmbeddingGateway([primary, fallback], SearchSettings(max_attempts=2, retry_delay_ms=1))
    raises_code("UPSTREAM_TIMEOUT", lambda: run(gw.embed("x", "hh")))
    assert primary.calls == 1
    assert fallback.calls == 0
