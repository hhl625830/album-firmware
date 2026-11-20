"""test_asr_api.py — `/asr/transcribe` 的契约测试（TestClient，无需真供应商）

这里断言的是**后端会依赖的形状**，而不是内部实现：
    - 成功：恰好四个字段 text / confidence / provider / ms；
    - 「没听清」= 200 + text=""（不是 4xx）；
    - 坏字节 = 400 + `{code, message}`（不是 FastAPI 的 `{"detail": ...}`）；
    - 超频/超预算 = 429 QUOTA_EXCEEDED；
    - 供应商连续失败 = 502，且熔断打开后**立即**失败（不每次等 2.5s）。
"""

from __future__ import annotations

import base64

import pytest
from fastapi.testclient import TestClient

from app.asr.router import set_service
from app.asr.service import AsrService, build_service
from app.config import Settings, load_settings
from app.main import app
from app.model_gateway.client import ModelGateway
from app.model_gateway.providers import ProviderError
from tests.conftest import make_wav

client = TestClient(app)


@pytest.fixture(autouse=True)
def fresh_service():
    """每个用例一套全新的 gateway：熔断与计量都是有状态的，跨用例共享会互相污染。"""
    set_service(build_service(load_settings()))
    yield
    set_service(None)


def post(wav: bytes, household: str = "hh-test", mock_text: str | None = None):
    payload = {
        "audio_b64": base64.b64encode(wav).decode("ascii"),
        "sample_rate": 16_000,
        "format": "wav",
        "language": "zh",
        "household_id": household,
    }
    if mock_text is not None:
        payload["mock_text"] = mock_text
    return client.post("/asr/transcribe", json=payload)


def test_healthz_reports_provider():
    res = client.get("/healthz")
    assert res.status_code == 200
    body = res.json()
    assert body["ok"] is True
    assert body["provider"] == "mock"  # 默认桩；生产切 openai_compat


def test_transcribe_ok_shape():
    res = post(make_wav(800))
    assert res.status_code == 200
    body = res.json()
    assert set(body.keys()) == {"text", "confidence", "provider", "ms"}
    assert body["text"] == "找一下去年在海边拍的照片"
    assert body["provider"] == "mock"
    assert body["confidence"] > 0
    assert body["ms"] >= 0


def test_empty_text_is_200_and_empty():
    """「用户没说话」= 200 + 空文本。写成 4xx 会让失败率告警把清嗓子算成故障。"""
    res = post(make_wav(800), mock_text="")
    assert res.status_code == 200
    body = res.json()
    assert body["text"] == ""
    assert body["confidence"] == 0.0


def test_single_char_counts_as_empty():
    """1 个字的识别结果按「没听清」处理（与后端 <2 字同一口径）。"""
    res = post(make_wav(800), mock_text="嗯")
    assert res.status_code == 200
    assert res.json()["text"] == ""


def test_invalid_base64():
    res = client.post(
        "/asr/transcribe",
        json={"audio_b64": "!!!not-base64!!!", "household_id": "hh"},
    )
    assert res.status_code == 400
    assert res.json() == {"code": "INVALID_AUDIO", "message": "audio_b64 不是合法的 base64"}


def test_invalid_wav_bytes():
    res = post(b"this is definitely not a wav file, just text bytes")
    assert res.status_code == 400
    assert res.json()["code"] == "INVALID_AUDIO"


def test_too_long_is_distinct_code():
    """超时长用 TOO_LONG 而不是 INVALID_AUDIO：前者是设备状态机 bug，后者是格式错误。"""
    res = post(make_wav(11_000))
    assert res.status_code == 400
    assert res.json()["code"] == "TOO_LONG"


def test_rate_limit_by_household():
    cfg = Settings(provider="mock", metering_window_calls=2)
    set_service(AsrService(ModelGateway(_mock_providers(), cfg), cfg))
    assert post(make_wav(400), household="hh-rate").status_code == 200
    assert post(make_wav(400), household="hh-rate").status_code == 200
    res = post(make_wav(400), household="hh-rate")
    assert res.status_code == 429
    assert res.json()["code"] == "QUOTA_EXCEEDED"
    # 另一个 household 不受影响（分片键必须真的分片）
    assert post(make_wav(400), household="hh-other").status_code == 200


def test_daily_budget_exhausted():
    cfg = Settings(provider="mock", daily_audio_budget_ms=500)
    set_service(AsrService(ModelGateway(_mock_providers(), cfg), cfg))
    assert post(make_wav(800), household="hh-budget").status_code == 200  # 800ms 已超额
    res = post(make_wav(400), household="hh-budget")
    assert res.status_code == 429
    assert res.json()["code"] == "QUOTA_EXCEEDED"


def test_circuit_opens_after_repeated_upstream_failure():
    cfg = Settings(provider="mock", circuit_fail_threshold=3, retry_delay_ms=1, max_attempts=1)
    gateway = ModelGateway([_BoomProvider()], cfg)
    set_service(AsrService(gateway, cfg))

    for _ in range(3):
        res = post(make_wav(400), household="hh-circuit")
        assert res.status_code == 502
        assert res.json()["code"] == "UPSTREAM_ERROR"

    # 第 4 次：熔断已打开，直接 502 CIRCUIT_OPEN（不再等供应商超时）
    res = post(make_wav(400), household="hh-circuit")
    assert res.status_code == 502
    assert res.json()["code"] == "CIRCUIT_OPEN"


class _BoomProvider:
    """永远 5xx 的供应商，用来验证「重试 → 熔断」这条路径不需要真供应商。"""

    name = "boom"

    async def transcribe(self, wav_bytes: bytes, language: str, timeout_s: float, mock_text=None):
        raise ProviderError("server", "boom", 500)


def _mock_providers():
    from app.model_gateway.providers.mock import MockProvider

    return [MockProvider()]


# ---------------- 供应商装配：拼错不能静默退回 mock ----------------
# 生产上最贵的事故是「以为在跑真供应商，其实还在跑桩」—— 它不会报错，
# 只会让所有检索都用同一句话去查。所以装配阶段必须抛错，而不是降级。


def test_unknown_provider_fails_loudly():
    cfg = Settings(provider="opnai")
    with pytest.raises(RuntimeError) as err:
        build_providers_for(cfg)
    assert "opnai" in str(err.value)


def test_openai_compat_requires_credentials():
    cfg = Settings(provider="openai_compat", base_url="", api_key="")
    with pytest.raises(RuntimeError):
        build_providers_for(cfg)


def test_openai_compat_endpoint_composition():
    """只钉 URL 形状：`{base}/v1/audio/transcriptions`。协议细节靠真供应商联调验。"""
    from app.model_gateway.providers.openai_compat import OpenAICompatProvider

    p = OpenAICompatProvider("https://asr.example.com/", "k-123", "whisper-1")
    assert p.name == "openai-compat"
    assert p._endpoint == "https://asr.example.com/v1/audio/transcriptions"


def build_providers_for(cfg: Settings):
    """把 client.py 的装配函数取出来用（保持装配逻辑单一来源）。"""
    from app.model_gateway.client import build_providers

    return build_providers(cfg)
