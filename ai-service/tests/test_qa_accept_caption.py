"""test_qa_accept_caption.py — QA 独立验收：openai_compat 真响应解析 + household_id 不下发模型

T05 必做 #4 的 ai-service 半边。工程师已有 test_caption_gateway.py 覆盖网关纪律，
这里只补两件其没覆盖的事：
    1. openai_compat 供应商的两种真实响应文本形态：纯 JSON 与 caption:/tags: 逐行文本；
    2. household_id 只到 ai-service 审计层，绝不下发给模型（gateway 与 provider 双层断言）。
"""

from __future__ import annotations

import asyncio
import json

import pytest

from app.caption.config import CaptionSettings
from app.model_gateway.providers import CaptionResult, VlmError
from app.model_gateway.providers.vlm_openai_compat import (
    OpenAICompatVlmProvider,
    _parse_content,
)
from app.model_gateway.vlm_client import VlmGateway


def run(coro):
    return asyncio.run(coro)


# ---------------- 响应解析：两种真实格式 ----------------


def test_pure_json_response_is_parsed():
    """模型只吐一个 JSON 对象（系统提示词要求的主格式）。"""
    content = json.dumps(
        {"caption": "海边的落日与沙滩", "tags": ["海边", "落日", "  ", "海边"]},
        ensure_ascii=False,
    )
    caption, tags = _parse_content(content)
    assert caption == "海边的落日与沙滩"
    # 解析器只清洗空项、不负责去重；去重是 CaptionService 的职责（下方另有断言）
    assert tags == ["海边", "落日", "海边"]


def test_truncated_json_response_is_rejected():
    """被 max_tokens 截断的半个 JSON 绝不进兜底，否则原文会当 caption 落库。"""
    for broken in (
        '{"caption":"粉色水彩花朵的花瓣中隐现婴儿人脸。","',
        '{"caption":"花园", "tags":["花',
        '[{"caption":"未完成',
    ):
        with pytest.raises(VlmError) as err:
            _parse_content(broken)
        assert err.value.kind == "server"


def test_caption_tags_text_response_is_parsed():
    """模型没听提示词、吐了 caption:/tags: 逐行文本时的兜底解析。"""
    content = "caption: 孩子的周岁宴\ntags: 周岁, 生日蛋糕、家人 亲友"
    caption, tags = _parse_content(content)
    assert caption == "孩子的周岁宴"
    assert tags[:3] == ["周岁", "生日蛋糕", "家人"]


def test_text_response_with_chinese_colon_and_no_prefix():
    content = "caption：雨天的窗台\ntags：雨伞，窗台"
    caption, tags = _parse_content(content)
    assert caption == "雨天的窗台"
    assert tags == ["雨伞", "窗台"]


def test_unparseable_response_raises_vlm_error():
    """空文本报 server；有前缀文本走兜底、没前缀首行当 caption（设计如此）。"""
    for bad in ("", "   \n  "):
        with pytest.raises(VlmError) as err:
            _parse_content(bad)
        assert err.value.kind == "server"
    caption, _ = _parse_content("```json\n不是内容\n```")
    assert caption == "```json"  # 无 caption:/tags: 前缀时首行兜底当 caption


def test_tags_capped_at_12():
    content = "caption: x\ntags: " + ",".join(f"t{i}" for i in range(20))
    _, tags = _parse_content(content)
    assert len(tags) == 12


# ---------------- household_id 不下发模型 ----------------


class FakeResponse:
    def __init__(self, status_code: int, payload: dict) -> None:
        self.status_code = status_code
        self._payload = payload

    def json(self) -> dict:
        return self._payload


class RecordingAsyncClient:
    """替换 httpx.AsyncClient，记录真正发给供应商的 payload。"""

    last_payload: dict | None = None
    content: str = '{"caption":"海边","tags":["海边"]}'

    def __init__(self, *args, **kwargs) -> None:
        pass

    async def __aenter__(self):
        return self

    async def __aexit__(self, *args):
        return False

    async def post(self, url, json=None, headers=None):
        RecordingAsyncClient.last_payload = json
        return FakeResponse(
            200,
            {"choices": [{"message": {"content": RecordingAsyncClient.content}}]},
        )


def test_openai_compat_payload_has_no_household_id(monkeypatch):
    """供应商看到的 payload 只有图片 data URI 与提示词，没有户号。"""
    import app.model_gateway.providers.vlm_openai_compat as mod

    monkeypatch.setattr(mod.httpx, "AsyncClient", RecordingAsyncClient)
    RecordingAsyncClient.last_payload = None
    provider = OpenAICompatVlmProvider("https://vlm.example", "qa-key", "qa-model")
    result = run(provider.describe(b"\xff\xd8qa-l0-bytes\xff\xd9", 3.0))

    assert result.caption == "海边"
    payload = RecordingAsyncClient.last_payload
    assert payload is not None
    assert "household_id" not in payload
    assert "qa-secret-household" not in json.dumps(payload, ensure_ascii=False)
    image_url = payload["messages"][1]["content"][1]["image_url"]["url"]
    assert image_url.startswith("data:image/jpeg;base64,")
    # data URI 里解出的就是原始 L0 字节，没有重编码
    import base64

    assert base64.b64decode(image_url.split(",", 1)[1]) == b"\xff\xd8qa-l0-bytes\xff\xd9"


def test_gateway_drops_household_id_before_provider(monkeypatch):
    """gateway 签名保留 household_id 供审计，但调用 provider 时绝不传下去。"""

    class SpyProvider:
        name = "spy"

        def __init__(self):
            self.calls = []

        async def describe(self, image_bytes: bytes, timeout_s: float) -> CaptionResult:
            self.calls.append((image_bytes, timeout_s))
            return CaptionResult("海边", ["海边"], "spy", 1)

    spy = SpyProvider()
    gw = VlmGateway([spy], CaptionSettings(max_attempts=1))
    result = run(gw.describe(b"l0", "qa-secret-household"))

    assert result.caption == "海边"
    assert len(spy.calls) == 1
    assert spy.calls[0][0] == b"l0"
    assert "qa-secret-household" not in repr(spy.calls), "户号不得进入任何 provider 入参"
    assert not hasattr(gw, "metering")


def test_caption_service_dedups_tags_end_to_end():
    """解析器允许重复 tag，但端到端服务层必须去重（不污染 search_text）。"""
    from app.caption.schemas import CaptionRequest
    from app.caption.service import CaptionService

    class StubGateway:
        async def describe(self, image_bytes, household_id):
            return CaptionResult("海边 落日", ["海边", "落日", "  ", "海边"], "stub", 1)

    svc = CaptionService(StubGateway())
    resp = run(svc.describe(CaptionRequest(
        image_b64="aGVsbG8=", household_id="qa-household-check"
    )))
    assert resp.tags == ["海边", "落日"]
