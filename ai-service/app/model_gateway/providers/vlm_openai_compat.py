"""providers/vlm_openai_compat.py — OpenAI 兼容 chat/completions 图片描述适配器

只把 **L0 原字节**以 data URI 发出（`data:image/jpeg;base64,...`），不读文件、
不缩放、不重编码。厂商与模型名由 VLM_BASE_URL / VLM_MODEL 决定，代码不写死厂商。

错误分类与其他 provider 一致：timeout 不重试、network/server 重试一次、client 不重试。
**异常 message 里绝不带响应正文**（响应正文可能是模型输出，禁止进日志）。
"""

from __future__ import annotations

import base64
import json
import re
import time

import httpx

from . import CaptionResult, VlmError

_SYSTEM_PROMPT = (
    "你是相册描述助手。只输出一个 JSON 对象，形如 "
    '{"caption":"一句话描述","tags":["标签1","标签2"]}，不要解释、不要 Markdown。'
)
_USER_PROMPT = "请描述这张照片，并给出若干简短标签。"
_MAX_TAGS = 12


def _split_after_colon(line: str) -> str:
    """兼容英文/中文冒号，只取第一段。"""
    for sep in (":", "："):
        if sep in line:
            return line.split(sep, 1)[1].strip()
    return ""


def _parse_content(content: str) -> tuple[str, list[str]]:
    """把模型文本归一成 (caption, tags)。解析不了就报 server，绝不把原文当标签塞进库。"""
    text = (content or "").strip()
    if not text:
        raise VlmError("server", "模型返回空文本")

    # 首选：严格 JSON
    try:
        obj = json.loads(text)
    except (ValueError, TypeError):
        obj = None
    if isinstance(obj, dict):
        cap = obj.get("caption")
        tgs = obj.get("tags")
        if isinstance(cap, str) and isinstance(tgs, list) and all(isinstance(t, str) for t in tgs):
            tags = [t.strip() for t in tgs if t.strip()]
            return cap.strip(), tags[:_MAX_TAGS]

    # 截断的 JSON 绝不进兜底：以 { 或 [ 开头却解析失败，说明是 max_tokens
    # 截断/模型吐了半个对象。放行会把 `{"caption":"...` 原文当 caption 落库，
    # 搜索_text 从此带着 JSON 噪声，且 label_source=vlm 看起来像真标签。
    if text.startswith(("{", "[")):
        raise VlmError("server", "模型返回 JSON 无法解析（疑似截断）")

    # 兜底：逐行 `caption: ...` / `tags: a, b, c`；没有前缀时首行当 caption
    caption = ""
    tags: list[str] = []
    for line in text.splitlines():
        s = line.strip()
        low = s.lower()
        if low.startswith("caption") and len(s) > len("caption"):
            caption = _split_after_colon(s)
        elif low.startswith("tags") and len(s) > len("tags"):
            raw = _split_after_colon(s)
            tags = [p.strip() for p in re.split(r"[,，、\s]+", raw) if p.strip()]
        elif not caption:
            caption = s
    if not caption and not tags:
        raise VlmError("server", "模型返回格式无法解析")
    return caption, tags[:_MAX_TAGS]


class OpenAICompatVlmProvider:
    """OpenAI 兼容视觉端点。

    Args:
        base_url: 例如 ``https://api.example.com``（不带末尾斜杠，不带 /v1）
        api_key: Bearer 令牌
        model: 模型名
    """

    def __init__(self, base_url: str, api_key: str, model: str) -> None:
        self.name = "openai-compat"
        self._endpoint = base_url.rstrip("/") + "/v1/chat/completions"
        self._api_key = api_key
        self._model = model

    async def describe(self, image_bytes: bytes, timeout_s: float) -> CaptionResult:
        started = time.perf_counter()
        data_uri = "data:image/jpeg;base64," + base64.b64encode(image_bytes).decode("ascii")
        payload = {
            "model": self._model,
            "messages": [
                {"role": "system", "content": _SYSTEM_PROMPT},
                {
                    "role": "user",
                    "content": [
                        {"type": "text", "text": _USER_PROMPT},
                        {"type": "image_url", "image_url": {"url": data_uri}},
                    ],
                },
            ],
            # 中文 JSON（caption + 最多 12 个标签）在 200 token 处偶发被截断，
            # 截断串会被 _parse_content 的逐行兜底当成 caption 写库（真实踩过）。
            # 1024 是上限不是实耗，正常输出仍在 100~200；提高只为消除尾部截断。
            "max_tokens": 1024,
            "temperature": 0,
        }
        headers = {"authorization": f"Bearer {self._api_key}"}

        try:
            async with httpx.AsyncClient(timeout=timeout_s) as client:
                resp = await client.post(self._endpoint, json=payload, headers=headers)
        except httpx.TimeoutException as exc:
            raise VlmError("timeout", f"供应商超时（{timeout_s}s）") from exc
        except httpx.HTTPError as exc:
            # 不拼 exc / resp.text：里面可能有模型输出，禁止进日志
            raise VlmError("network", "供应商连接失败") from exc

        if resp.status_code >= 500:
            raise VlmError("server", f"供应商 5xx：{resp.status_code}", resp.status_code)
        if resp.status_code >= 400:
            raise VlmError("client", f"供应商 4xx：{resp.status_code}", resp.status_code)

        try:
            body = resp.json()
        except ValueError as exc:
            raise VlmError("server", "供应商返回的不是 JSON") from exc

        choices = body.get("choices") if isinstance(body, dict) else None
        first = choices[0] if isinstance(choices, list) and choices else None
        message = first.get("message") if isinstance(first, dict) else None
        content = message.get("content") if isinstance(message, dict) else None
        if not isinstance(content, str):
            raise VlmError("server", "供应商响应缺少文本内容")

        caption, tags = _parse_content(content)
        return CaptionResult(
            caption=caption,
            tags=tags,
            provider=self.name,
            ms=int((time.perf_counter() - started) * 1000),
        )
