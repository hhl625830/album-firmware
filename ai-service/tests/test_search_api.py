"""test_search_api.py — POST /search/query 契约与错误码（QA / T05）

断言的是**后端会依赖的形状**，不是内部实现：
    - 成功：恰好 vector / dim / provider / ms 四字段，512 维全有限数；
    - 同文本同向量（mock 供应商的确定性），不同文本不同向量；
    - 400 INVALID_TEXT / 429 QUOTA_EXCEEDED / 502 UPSTREAM_ERROR / 504 UPSTREAM_TIMEOUT；
    - 熔断打开后 502 CIRCUIT_OPEN，且不再调用供应商；
    - /healthz 暴露 search_provider / embed_dim；
    - 配置错误（乱码 provider / 缺凭据）启动即失败。
"""

from __future__ import annotations

import math

import pytest
from fastapi.testclient import TestClient

from app.config import SearchSettings, load_search_settings
from app.errors import ApiError
from app.main import app
from app.model_gateway.embedding_client import EmbeddingGateway
from app.model_gateway.providers import EmbedError
from app.model_gateway.providers.embedding_mock import MockEmbeddingProvider
from app.search.router import set_service
from app.search.service import SearchService
from tests.conftest import ScriptedEmbeddingProvider, embedding_result

client = TestClient(app)


@pytest.fixture(autouse=True)
def fresh_search_service():
    """每个用例一套全新单例：计量/熔断有状态，跨用例共享会互相污染。"""
    set_service(None)
    yield
    set_service(None)


def post(text="找海边的照片", household="hh-api-test", **extra):
    payload = {"text": text, "household_id": household}
    payload.update(extra)
    return client.post("/search/query", json=payload)


def inject(provider, cfg: SearchSettings | None = None):
    cfg = cfg or SearchSettings(provider="mock")
    set_service(SearchService(EmbeddingGateway([provider], cfg), cfg))
    return provider


# ---------------- 成功契约 ----------------


def test_search_query_endpoint_ok_shape():
    res = post()
    assert res.status_code == 201 or res.status_code == 200
    body = res.json()
    assert set(body.keys()) == {"vector", "dim", "provider", "ms"}
    assert body["dim"] == 512
    assert len(body["vector"]) == 512
    assert all(isinstance(v, (int, float)) and math.isfinite(v) for v in body["vector"])
    assert body["provider"] == "mock"
    assert isinstance(body["ms"], int) and body["ms"] >= 0


def test_mock_embedding_is_deterministic_and_text_sensitive():
    """mock 供应商必须「同文本同向量、不同文本不同向量」，否则真模式排序不可验收。"""
    a = post("找海边", household="hh-det").json()["vector"]
    b = post("找海边", household="hh-det").json()["vector"]
    c = post("找猫", household="hh-det").json()["vector"]
    assert a == b
    assert a != c


def test_optional_fields_do_not_break_contract():
    """request_id / top_k 都是兼容字段；缺省也能出完整向量。"""
    res = client.post(
        "/search/query",
        json={"text": "火箭发射", "household_id": "hh-opt", "request_id": "req-1", "top_k": 9},
    )
    assert res.status_code in (200, 201)
    assert len(res.json()["vector"]) == 512
    assert set(res.json().keys()) == {"vector", "dim", "provider", "ms"}


# ---------------- 错误码 ----------------


@pytest.mark.parametrize("bad_text", ["", "   ", "找" * 513])
def test_invalid_text_is_400_invalid_text(bad_text):
    res = post(bad_text)
    assert res.status_code == 400
    assert res.json()["code"] == "INVALID_TEXT"
    assert set(res.json().keys()) == {"code", "message"}


def test_rate_limit_is_429_and_sharded_by_household():
    cfg = SearchSettings(provider="mock", metering_window_calls=1)
    inject(MockEmbeddingProvider(cfg.embed_dim), cfg)
    assert post("找海边", household="hh-rate").status_code in (200, 201)
    limited = post("找海边", household="hh-rate")
    assert limited.status_code == 429
    assert limited.json()["code"] == "QUOTA_EXCEEDED"
    # 另一个户不受影响：分片键必须真的分片
    assert post("找海边", household="hh-other").status_code in (200, 201)


def test_upstream_timeout_is_504_without_retry():
    stub = ScriptedEmbeddingProvider([EmbedError("timeout", "慢")])
    inject(stub, SearchSettings(provider="mock", max_attempts=2, retry_delay_ms=1))
    res = post()
    assert res.status_code == 504
    assert res.json()["code"] == "UPSTREAM_TIMEOUT"
    assert stub.calls == 1  # 超时不重试


def test_client_error_is_502_and_no_retry():
    stub = ScriptedEmbeddingProvider([EmbedError("client", "bad request", 400)])
    inject(stub, SearchSettings(provider="mock", max_attempts=2, retry_delay_ms=1))
    res = post()
    assert res.status_code == 502
    assert res.json()["code"] == "UPSTREAM_ERROR"
    assert stub.calls == 1  # 4xx 是请求形状问题，重试无意义


def test_server_error_retries_once_then_502():
    stub = ScriptedEmbeddingProvider([EmbedError("server", "boom", 503)])
    inject(stub, SearchSettings(provider="mock", max_attempts=2, retry_delay_ms=1))
    res = post()
    assert res.status_code == 502
    assert res.json()["code"] == "UPSTREAM_ERROR"
    assert stub.calls == 2  # 5xx 重试 1 次


def test_circuit_open_is_502_and_skips_provider():
    cfg = SearchSettings(provider="mock", circuit_fail_threshold=1, max_attempts=1, retry_delay_ms=1)
    stub = ScriptedEmbeddingProvider([EmbedError("server", "boom", 503)])
    inject(stub, cfg)
    first = post(household="hh-circuit")
    assert first.status_code == 502
    assert first.json()["code"] == "UPSTREAM_ERROR"
    second = post(household="hh-circuit")
    assert second.status_code == 502
    assert second.json()["code"] == "CIRCUIT_OPEN"
    assert stub.calls == 1  # 熔断打开后不再打供应商（快失败）


def test_missing_household_id_is_rejected_by_schema():
    res = client.post("/search/query", json={"text": "找海边"})
    assert res.status_code == 422  # Pydantic 必填校验发生在 service 之前


# ---------------- 维度校验（供应商返回半截向量不得直接进入余弦） ----------------


def test_wrong_dim_is_502_upstream_error():
    stub = ScriptedEmbeddingProvider([embedding_result(dim=8, vector=[0.0] * 8)])
    cfg = SearchSettings(provider="mock", embed_dim=512)
    inject(stub, cfg)
    res = post()
    assert res.status_code == 502
    assert res.json()["code"] == "UPSTREAM_ERROR"
    assert "维度" in res.json()["message"]


def test_non_finite_vector_is_502_upstream_error():
    stub = ScriptedEmbeddingProvider([embedding_result(vector=[float("nan")] + [0.0] * 511)])
    inject(stub, SearchSettings(provider="mock", embed_dim=512))
    res = post()
    assert res.status_code == 502
    assert res.json()["code"] == "UPSTREAM_ERROR"


# ---------------- healthz ----------------


def test_healthz_exposes_search_fields():
    body = client.get("/healthz").json()
    assert body["ok"] is True
    assert "search_provider" in body
    assert "embed_dim" in body
    assert body["search_provider"] == "mock"
    assert body["embed_dim"] == 512


# ---------------- 配置自检：拼错不静默跑桩 ----------------


def test_unknown_search_provider_fails_on_load(monkeypatch):
    monkeypatch.setenv("SEARCH_PROVIDER", "opnai-compat")
    with pytest.raises(RuntimeError) as err:
        load_search_settings()
    assert "opnai-compat" in str(err.value)


def test_openai_compat_requires_credentials(monkeypatch):
    monkeypatch.setenv("SEARCH_PROVIDER", "openai_compat")
    monkeypatch.delenv("SEARCH_BASE_URL", raising=False)
    monkeypatch.delenv("SEARCH_API_KEY", raising=False)
    with pytest.raises(RuntimeError) as err:
        load_search_settings()
    assert "SEARCH_BASE_URL" in str(err.value)


def test_openai_compat_settings_loads_with_credentials(monkeypatch):
    monkeypatch.setenv("SEARCH_PROVIDER", "openai_compat")
    monkeypatch.setenv("SEARCH_BASE_URL", "https://embed.example.com")
    monkeypatch.setenv("SEARCH_API_KEY", "sk-test")
    cfg = load_search_settings()
    assert cfg.provider == "openai_compat"
    assert cfg.providers == ["openai_compat"]
    assert cfg.embed_dim == 512
