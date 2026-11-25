"""test_caption_gateway.py — VLM 出网纪律（T02）

断言的是会烧钱/泄密/拖垮链路的几条纪律：
    1. mock 同字节逐字节相同（含 ms，不读时钟）；
    2. 未知 provider 在 load（=import 期）就抛错，服务起不来；
    3. timeout 不重试不换供应商；5xx / 网络各重试 1 次后换备用；
    4. VlmGateway **无 metering 属性**（复用音频计量是禁止的）；
    5. 供应商错误正文（可能夹带模型输出）绝不进 ApiError.message / caplog。
"""

from __future__ import annotations

import asyncio
from typing import Any

import pytest

from app.caption.config import CaptionSettings, load_caption_settings
from app.errors import ApiError
from app.model_gateway.providers import CaptionResult, VlmError
from app.model_gateway.vlm_client import (
    VlmGateway,
    build_gateway,
    build_vlm_providers,
)


def run(coro):
    return asyncio.run(coro)


def raises_code(code: str, fn):
    with pytest.raises(ApiError) as err:
        fn()
    assert err.value.code == code
    return err.value


def caption_result(provider: str = "stub", caption: str = "海边 落日") -> CaptionResult:
    return CaptionResult(caption=caption, tags=["海边", "落日"], provider=provider, ms=1)


class ScriptedVlmProvider:
    """按调用序列返回 CaptionResult 或抛 VlmError 的供应商桩。"""

    def __init__(self, outcomes: list[Any], name: str = "stub") -> None:
        self.name = name
        self.outcomes = list(outcomes)
        self.calls = 0

    async def describe(self, image_bytes: bytes, timeout_s: float) -> CaptionResult:
        index = min(self.calls, len(self.outcomes) - 1)
        self.calls += 1
        outcome = self.outcomes[index]
        if isinstance(outcome, BaseException):
            raise outcome
        return outcome


# ---------------- 默认装配与确定性 ----------------


def test_mock_gateway_is_byte_identical_for_same_l0(caplog):
    gateway = build_gateway(load_caption_settings())
    image = b"\xff\xd8\xff\xe0hardcoded-l0-bytes\xff\xd9"
    with caplog.at_level("INFO"):
        a = run(gateway.describe(image, "hh-a"))
        b = run(gateway.describe(image, "hh-b"))
    assert a == b, "同一 L0 字节两次产出必须逐字节相同（含 ms）"
    assert a.provider == "mock"
    assert a.caption and a.tags
    # 图像与文字都不许出现在日志里
    for text in (a.caption, *a.tags, image.decode("latin1")):
        assert text not in caplog.text


def test_unknown_provider_fails_at_load(monkeypatch):
    monkeypatch.setenv("VLM_PROVIDER", "typo")
    with pytest.raises(RuntimeError) as err:
        load_caption_settings()
    assert "typo" in str(err.value)


def test_build_providers_rejects_unknown_name():
    with pytest.raises(RuntimeError) as err:
        build_vlm_providers(CaptionSettings(provider="not-a-provider"))
    assert "not-a-provider" in str(err.value)


def test_openai_compat_needs_credentials(monkeypatch):
    monkeypatch.setenv("VLM_PROVIDER", "openai_compat")
    monkeypatch.delenv("VLM_BASE_URL", raising=False)
    monkeypatch.delenv("VLM_API_KEY", raising=False)
    with pytest.raises(RuntimeError):
        load_caption_settings()
    cfg = CaptionSettings(provider="openai_compat", base_url="", api_key="")
    with pytest.raises(RuntimeError):
        build_vlm_providers(cfg)


# ---------------- 超时 / 重试纪律 ----------------


def test_timeout_never_retries_and_never_fails_over():
    primary = ScriptedVlmProvider([VlmError("timeout", "slow")], name="primary")
    fallback = ScriptedVlmProvider([caption_result("fallback")], name="fallback")
    gw = VlmGateway([primary, fallback], CaptionSettings(max_attempts=2, retry_delay_ms=1))
    raises_code("UPSTREAM_TIMEOUT", lambda: run(gw.describe(b"x", "hh")))
    assert primary.calls == 1
    assert fallback.calls == 0, "超时不换供应商：换过去大概率同样超时"


def test_server_error_retries_exactly_once():
    stub = ScriptedVlmProvider(
        [VlmError("server", "500", 500), caption_result()]
    )
    gw = VlmGateway([stub], CaptionSettings(max_attempts=2, retry_delay_ms=1))
    result = run(gw.describe(b"x", "hh"))
    assert result.provider == "stub"
    assert stub.calls == 2


def test_network_error_retries_exactly_once():
    stub = ScriptedVlmProvider(
        [VlmError("network", "ECONNRESET"), caption_result()]
    )
    gw = VlmGateway([stub], CaptionSettings(max_attempts=2, retry_delay_ms=1))
    run(gw.describe(b"x", "hh"))
    assert stub.calls == 2


def test_client_error_is_not_retried():
    stub = ScriptedVlmProvider([VlmError("client", "400", 400)])
    gw = VlmGateway([stub], CaptionSettings(max_attempts=3, retry_delay_ms=1))
    raises_code("UPSTREAM_ERROR", lambda: run(gw.describe(b"x", "hh")))
    assert stub.calls == 1


def test_max_attempts_respected_when_always_failing():
    stub = ScriptedVlmProvider([VlmError("server", "500", 500)])
    gw = VlmGateway([stub], CaptionSettings(max_attempts=3, retry_delay_ms=1))
    raises_code("UPSTREAM_ERROR", lambda: run(gw.describe(b"x", "hh")))
    assert stub.calls == 3


# ---------------- 熔断与无计量 ----------------


def test_circuit_opens_and_fails_fast():
    cfg = CaptionSettings(circuit_fail_threshold=2, max_attempts=1, retry_delay_ms=1)
    stub = ScriptedVlmProvider([VlmError("server", "500", 500)])
    gw = VlmGateway([stub], cfg)
    raises_code("UPSTREAM_ERROR", lambda: run(gw.describe(b"x", "hh")))
    raises_code("UPSTREAM_ERROR", lambda: run(gw.describe(b"x", "hh")))
    assert gw.breaker.state == "open"
    before = stub.calls
    raises_code("CIRCUIT_OPEN", lambda: run(gw.describe(b"x", "hh")))
    assert stub.calls == before, "熔断期间一次都不许打供应商"


def test_success_resets_circuit():
    cfg = CaptionSettings(circuit_fail_threshold=1, max_attempts=1, retry_delay_ms=1)
    stub = ScriptedVlmProvider([VlmError("server", "500", 500), caption_result()])
    gw = VlmGateway([stub], cfg)
    raises_code("UPSTREAM_ERROR", lambda: run(gw.describe(b"x", "hh")))
    assert gw.breaker.state == "open"
    # 打开期 30s，测试不等时钟：显式模拟半开试探成功
    gw.breaker.on_success()
    assert gw.breaker.state == "closed"
    assert run(gw.describe(b"x", "hh")).provider == "stub"
    assert gw.breaker.state == "closed"


def test_gateway_has_no_metering_attribute():
    gw = build_gateway(load_caption_settings())
    assert not hasattr(gw, "metering"), "VLM 不接音频计量，VlmGateway 不得有 metering"


# ---------------- 主备与日志脱敏 ----------------


def test_fallback_takes_over_on_5xx():
    primary = ScriptedVlmProvider([VlmError("server", "500", 500)], name="primary")
    fallback = ScriptedVlmProvider([caption_result("fallback")], name="fallback")
    gw = VlmGateway([primary, fallback], CaptionSettings(max_attempts=2, retry_delay_ms=1))
    result = run(gw.describe(b"x", "hh"))
    assert result.provider == "fallback"
    assert primary.calls == 2
    assert fallback.calls == 1


def test_provider_error_text_never_leaks_into_api_error(caplog):
    """供应商正文可能是模型输出（家庭私事）：只存枚举码，不拼进 message / 日志。"""
    secret = "SECRET_MODEL_OUTPUT_孩子的周岁宴"
    stub = ScriptedVlmProvider([VlmError("server", secret, 500)])
    gw = VlmGateway([stub], CaptionSettings(max_attempts=1, retry_delay_ms=1))
    err = raises_code("UPSTREAM_ERROR", lambda: run(gw.describe(b"x", "hh")))
    assert secret not in err.message
    assert secret not in caplog.text
