"""test_caption_api.py — POST /caption 契约与日志脱敏（T04）

覆盖：成功响应形状、错误体是 {code,message} 而非 FastAPI detail、
image_b64 / caption 明文 / household_id 不进 caplog、/healthz 暴露 caption_provider。
"""

from __future__ import annotations

import base64

import pytest
from fastapi.testclient import TestClient

from app.caption.config import CaptionSettings
from app.caption.router import reset_service, set_service
from app.caption.service import CaptionService
from app.main import app
from app.model_gateway.providers import CaptionResult, VlmError
from app.model_gateway.vlm_client import VlmGateway
from tests.test_caption_gateway import ScriptedVlmProvider

client = TestClient(app)

IMAGE = b"\xff\xd8\xff\xe0FAKE-L0-BYTES\xff\xd9"


def payload(image: bytes = IMAGE, household: str = "hh-private-001") -> dict:
    return {
        "image_b64": base64.b64encode(image).decode("ascii"),
        "household_id": household,
        "request_id": "req-1",
    }


def jpeg_with_edge(edge: int) -> bytes:
    """造一个只有 SOF 头、声明长边为 edge 的假 JPEG（用于尺寸复核）。"""
    seg = bytes([0x08]) + edge.to_bytes(2, "big") + edge.to_bytes(2, "big")
    seg += bytes([0x01, 0x11, 0x00, 0x00])
    return b"\xff\xd8\xff\xc0" + (len(seg) + 2).to_bytes(2, "big") + seg + b"\xff\xd9"


@pytest.fixture(autouse=True)
def _reset_caption_service():
    reset_service(CaptionSettings())
    yield
    set_service(None)


def test_healthz_exposes_caption_provider():
    r = client.get("/healthz")
    assert r.status_code == 200
    assert r.json()["caption_provider"] == "mock"


def test_caption_success_contract():
    r = client.post("/caption", json=payload())
    assert r.status_code == 200
    body = r.json()
    assert set(body.keys()) == {"caption", "tags", "provider", "ms"}
    assert isinstance(body["caption"], str) and body["caption"]
    assert isinstance(body["tags"], list) and all(isinstance(t, str) for t in body["tags"])
    assert body["provider"] == "mock"
    assert isinstance(body["ms"], int)


def test_caption_is_deterministic_for_same_l0():
    a = client.post("/caption", json=payload()).json()
    b = client.post("/caption", json=payload()).json()
    assert a == b, "mock 档同一 L0 字节端到端响应必须逐字节相同"


def test_invalid_base64_returns_code_message_not_detail():
    r = client.post("/caption", json={**payload(), "image_b64": "not-base64!!"})
    assert r.status_code == 400
    body = r.json()
    assert body["code"] == "INVALID_IMAGE"
    assert "message" in body
    assert "detail" not in body


def test_oversized_l0_is_rejected_without_scaling():
    r = client.post("/caption", json=payload(jpeg_with_edge(2000)))
    assert r.status_code == 400
    assert r.json()["code"] == "INVALID_IMAGE"


def test_gateway_errors_map_to_contract_codes():
    set_service(
        CaptionService(
            VlmGateway(
                [ScriptedVlmProvider([VlmError("timeout", "slow")])],
                CaptionSettings(max_attempts=1),
            )
        )
    )
    r = client.post("/caption", json=payload())
    assert r.status_code == 504
    assert r.json()["code"] == "UPSTREAM_TIMEOUT"

    set_service(
        CaptionService(
            VlmGateway(
                [ScriptedVlmProvider([VlmError("server", "500", 500)])],
                CaptionSettings(max_attempts=1, retry_delay_ms=1),
            )
        )
    )
    r = client.post("/caption", json=payload())
    assert r.status_code == 502
    assert r.json()["code"] == "UPSTREAM_ERROR"


def test_no_image_or_text_in_logs(caplog):
    with caplog.at_level("INFO"):
        body = client.post("/caption", json=payload()).json()
    text = caplog.text
    assert payload()["image_b64"] not in text
    assert payload()["household_id"] not in text
    assert body["caption"] not in text
    for tag in body["tags"]:
        assert tag not in text


def test_response_normalizes_provider_tags():
    result = CaptionResult(
        caption="  海边 落日  ",
        tags=["海边", "海边", "  ", "落日", 42],
        provider="mock",
        ms=7,
    )
    set_service(
        CaptionService(VlmGateway([ScriptedVlmProvider([result])], CaptionSettings()))
    )
    body = client.post("/caption", json=payload()).json()
    assert body["caption"] == "海边 落日"
    assert body["tags"] == ["海边", "落日"]
    assert body["ms"] == 7
