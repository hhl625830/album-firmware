"""test_asr_eval.py — ai-service 的 ASR 离线评测（TestClient + mock 供应商）

定位：这不是「真供应商识别准确率」的评测（那需要真录音 + 真密钥，属于 PRD 待确认项），
而是**服务边界的回归评测**：给定供应商返回什么文本，ai-service 应该向后端交付什么形状的文本。
准确率会随供应商变化，边界不该随供应商变化 —— 后者才是本文件要钉住的东西。

四条纪律（否则数字/断言就不可复现）：
    1. 不联网、不用真密钥：mock 供应商由 ASR_PROVIDER 默认值给出，mock_text 直接指定识别结果；
    2. 不依赖墙钟：只断言 ms >= 0（真耗时），不用它做等值判定；
    3. 每个用例重建 service：熔断与按 household 的计量都是有状态的，跨用例共享会互相污染
       （照 test_asr_api.py 的 fresh_service 写法），且每个用例用自己的 household 分片；
    4. 用例集在 tests/fixtures/asr_eval_set.json，加用例是改数据不是改代码。

职责分工（红了一条该改哪一层，先看这里）：
    - ai-service 负责：b64 解码、WAV 契约校验、**短文本判空**（MIN_TEXT_CHARS=2，与后端
      voice.service.ts 的 countChars(...) < 2 同口径）、原样交付文本（只 strip 首尾）；
    - 后端负责：64 字截断（clampTranscript）、标点/停用词归一与 2-gram 分词（lexical.ts）、
      空结果 → status='not_found'；
    - 供应商负责：真实识别质量。
所以本文件**不看** 64 字截断、**不看** 标点归一 —— 在这里断言它们，等于把后端的行为搬进
ai-service 的测试，一改就红，且红了也指不出真正的责任人。
"""

from __future__ import annotations

import base64
import json
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

from app.asr.router import set_service
from app.asr.service import MIN_TEXT_CHARS, build_service
from app.config import load_settings
from app.main import app
from tests.conftest import make_wav

FIXTURE_PATH = Path(__file__).parent / "fixtures" / "asr_eval_set.json"
EVAL_SET = json.loads(FIXTURE_PATH.read_text(encoding="utf-8"))
CASES: list[dict] = EVAL_SET["cases"]

# 后端 clampTranscript 的上限（64 字）。这里引用它只是为了「断言 ai-service 不截断」，
# 不复制实现：64 这个数字的真值仍是 voice.service.ts 的 TRANSCRIPT_MAX_CHARS。
BACKEND_TRANSCRIPT_MAX_CHARS = 64

client = TestClient(app)


@pytest.fixture(autouse=True)
def fresh_service():
    """每个用例一套全新的 gateway：熔断与计量有状态，共享会互相污染。"""
    set_service(build_service(load_settings()))
    yield
    set_service(None)


def post_asr(mock_text: str | None = None, household: str = "hh-eval", duration_ms: int = 800):
    """发一次识别请求。WAV 用 800ms 合规静音（200..10500ms 契约内）。"""
    payload = {
        "audio_b64": base64.b64encode(make_wav(duration_ms)).decode("ascii"),
        "sample_rate": 16_000,
        "format": "wav",
        "language": "zh",
        "household_id": household,
    }
    if mock_text is not None:
        payload["mock_text"] = mock_text
    return client.post("/asr/transcribe", json=payload)


def cases_of(*kinds: str) -> list[dict]:
    return [case for case in CASES if case["kind"] in kinds]


# ---------------- 0. 用例集自身的完整性：数据错了，后面的全绿也没有意义 ----------------


def test_eval_set_is_wellformed():
    assert len(CASES) >= 16, f"评测集至少 16 条，实际 {len(CASES)} 条"
    ids = [case["id"] for case in CASES]
    assert len(ids) == len(set(ids)), f"用例 id 必须唯一：{ids}"

    kinds = {case["kind"] for case in CASES}
    expected_kinds = {"ok", "empty", "single", "long", "punct", "mixed"}
    assert expected_kinds.issubset(kinds), f"缺少类别：{sorted(expected_kinds - kinds)}"

    for kind in expected_kinds:
        count = len(cases_of(kind))
        assert count >= 2, f"类别 {kind} 只有 {count} 条，要求 >= 2 条"

    for case in CASES:
        assert isinstance(case["mock_text"], str), f"{case['id']} 的 mock_text 必须是字符串"
        assert isinstance(case["expect_text_nonempty"], bool), f"{case['id']} 缺少 expect_text_nonempty"
        # 短文本类必须期望为空，长/正常/混排类必须期望非空 —— 防止有人改数据把语义改反
        if case["kind"] in {"empty", "single"}:
            assert case["expect_text_nonempty"] is False, f"{case['id']}：{case['kind']} 必须期望为空"
        else:
            assert case["expect_text_nonempty"] is True, f"{case['id']}：{case['kind']} 必须期望非空"

    for case in cases_of("long"):
        assert len(case["mock_text"]) >= 120, f"{case['id']} 长句必须 >= 120 字，实际 {len(case['mock_text'])}"

    assert MIN_TEXT_CHARS == 2, "短文本阈值必须与后端 countChars(...) < 2 同口径"


# ---------------- 1. 主评测：逐条跑 /asr/transcribe ----------------


@pytest.mark.parametrize("case", CASES, ids=[case["id"] for case in CASES])
def test_transcribe_eval_case(case: dict):
    """通用断言：形状 + provider + ms + 文本是否为空 + 非空时原样返回（只 strip）。"""
    # 每个用例独立 household 分片：计量窗口按户计数，共用会撞 429
    res = post_asr(case["mock_text"], household=f"hh-eval-{case['id']}")
    assert res.status_code == 200, f"{case['id']} 期望 200，实际 {res.status_code}：{res.text}"

    body = res.json()
    # 恰好四个字段：多一个字段意味着契约被单方面扩展，后端的严格读取会漏掉它
    assert set(body.keys()) == {"text", "confidence", "provider", "ms"}
    assert body["provider"] == "mock"
    assert body["ms"] >= 0

    text = body["text"]
    if case["expect_text_nonempty"]:
        assert text != "", f"{case['id']} 期望非空，实际被吞成空串"
        # ai-service 只做 strip，不做任何裁剪/替换 —— 「原样交付」是这一层唯一的文本纪律
        assert text == case["mock_text"].strip(), f"{case['id']} 文本被改写了"
        assert body["confidence"] > 0, f"{case['id']} 非空文本必须带正置信度"
    else:
        assert text == "", f"{case['id']} 期望空串，实际 {text!r}"
        # 空但高置信度是自相矛盾的组合，必须在测试里就被拦住
        assert body["confidence"] == 0.0


# ---------------- 2. 「没听清」的三种形态必须同构 ----------------


def test_empty_and_single_char_are_indistinguishable():
    """空串 / 纯空白 / 单字 → 对外必须是同一个结果：200 + text=''。

    为什么重要：这三种在用户侧都是「没说话或没听清」，后端只按 text 是否为空分派；
    如果 ai-service 对「嗯」返回非空，后端就会拿一个字去检索，然后返回一堆无关照片。
    """
    for case in cases_of("empty", "single"):
        res = post_asr(case["mock_text"], household=f"hh-eval-{case['id']}")
        assert res.status_code == 200, f"{case['id']} 必须是 200（4xx 会让清嗓子算成故障）"
        body = res.json()
        assert body["text"] == "", f"{case['id']}（{case['mock_text']!r}）应判空，实际 {body['text']!r}"
        assert body["confidence"] == 0.0  # 空文本给 0 置信度：矛盾组合必须在日志里可见


# ---------------- 3. 长句不被 ai-service 截断（截断是后端职责） ----------------


def test_long_text_is_not_truncated_here():
    """ai-service 原样返回长句；64 字截断只发生在后端 voice.service.ts。

    断言「不截断」而不是「截到 64」是刻意的分工声明：如果哪天有人在 ai-service 里加了
    64 字截断，后端那层就变成双重截断的死代码，而 CLAUDE 口径里「谁截断」也就说不清了。
    """
    for case in cases_of("long"):
        original = case["mock_text"].strip()
        res = post_asr(case["mock_text"], household=f"hh-eval-{case['id']}")
        assert res.status_code == 200
        text = res.json()["text"]
        assert len(text) == len(original), f"{case['id']} 长度被改变：{len(original)} → {len(text)}"
        assert text == original
        # 明确超过后端截断线，证明这条用例真的能测出「截断被搬进 ai-service」
        assert len(text) > BACKEND_TRANSCRIPT_MAX_CHARS, f"{case['id']} 未超过 {BACKEND_TRANSCRIPT_MAX_CHARS} 字，测不出截断"


# ---------------- 4. 纯标点：当前行为如实记录（已知差距，不是期望） ----------------


def test_punct_only_text_passes_through_known_gap():
    """纯标点（"。。。"）当前**不会**被判空：ai-service 只看码点数（>=2 即放行）。

    这不是我认可的行为，而是现状的显式记账，理由有两条：
        1. 本期的硬约束是「语音链路运行时一行不改」，所以测试必须断言真实行为，
           而不是断言我们希望的、但代码里不存在的过滤；
        2. 端到端影响有限：这串标点交给后端 lexical.tokenize 后，normalize 会剥掉
           \\p{P}\\p{S} → token 为空 → rank 返回 [] → result.status='not_found'。
           也就是说「出不出图」是对的，偏差只出现在遥测上：这次会被记成
           status='ok' 而不是 'empty'，asr_empty 计数会偏低。
    要修就得改 ai-service 的判空口径（属于产品口径 + 运行时变更），应另开需求并同步后端阈值。
    """
    punct_cases = cases_of("punct")
    assert punct_cases, "评测集必须包含纯标点用例"
    for case in punct_cases:
        text = case["mock_text"]
        assert len(text) >= MIN_TEXT_CHARS, "本用例的前提是标点串长度 >= 判空阈值"
        res = post_asr(text, household=f"hh-eval-{case['id']}")
        assert res.status_code == 200
        body = res.json()
        assert body["text"] == text.strip(), f"{case['id']} 现状应原样返回，若变成空串说明判空口径已变更"
        assert body["confidence"] > 0


# ---------------- 5. 汇总（把评测集的统计打出来，便于人工复核） ----------------


def test_eval_summary(capsys: pytest.CaptureFixture[str]):
    """跑完整集并打印统计。断言在逐条用例里，这里只保证「整集都能跑完」这个事实。"""
    passed = 0
    for case in CASES:
        res = post_asr(case["mock_text"], household=f"hh-summary-{case['id']}")
        assert res.status_code == 200
        nonempty = res.json()["text"] != ""
        assert nonempty is case["expect_text_nonempty"], f"{case['id']} 与预期不符"
        passed += 1

    by_kind: dict[str, int] = {}
    for case in CASES:
        by_kind[case["kind"]] = by_kind.get(case["kind"], 0) + 1
    detail = "，".join(f"{kind}={by_kind[kind]}" for kind in sorted(by_kind))
    with capsys.disabled():
        print(f"\n[asr-eval] 用例 {passed}/{len(CASES)} 通过（{detail}），provider=mock，无需真供应商")
    assert passed == len(CASES)
