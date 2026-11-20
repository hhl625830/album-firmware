"""test_circuit.py — 熔断状态机（纯逻辑，时间由参数注入）

时间边界是这个模块唯一会写错的地方，所以每条断言都精确到毫秒：
    30s 窗口、5 次阈值、打开 30s、半开只放一个。
"""

from __future__ import annotations

from app.model_gateway.circuit import CLOSED, HALF_OPEN, OPEN, CircuitBreaker


def make_breaker() -> CircuitBreaker:
    return CircuitBreaker(fail_threshold=5, window_ms=30_000, open_ms=30_000)


def test_closed_allows_and_stays_closed_below_threshold():
    b = make_breaker()
    for i in range(4):
        b.on_failure(1_000 + i)
    assert b.state == CLOSED
    assert b.allow(2_000) is True


def test_opens_after_threshold():
    b = make_breaker()
    for i in range(5):
        b.on_failure(1_000 + i)
    assert b.state == OPEN
    assert b.allow(2_000) is False


def test_failures_outside_window_do_not_count():
    """4 次在窗口外 + 1 次在窗口内 ≠ 5 次：否则「一天偶尔失败几次」会累积成打开。"""
    b = make_breaker()
    for i in range(4):
        b.on_failure(i)  # 0..3 ms
    # 跳到 40s 后再失败一次：前 4 次已滑出 30s 窗口
    b.on_failure(40_000)
    assert b.state == CLOSED
    assert b.failure_count(40_000) == 1


def test_half_open_after_open_ms_and_closes_on_success():
    b = make_breaker()
    for i in range(5):
        b.on_failure(i)
    assert b.allow(30_000) is False  # 还没到 30s
    assert b.allow(31_000) is True  # 半开：放一个过去
    assert b.state == HALF_OPEN
    b.on_success()
    assert b.state == CLOSED
    assert b.allow(31_001) is True


def test_half_open_failure_reopens_immediately():
    b = make_breaker()
    for i in range(5):
        b.on_failure(i)
    assert b.allow(31_000) is True
    b.on_failure(31_100)
    assert b.state == OPEN
    assert b.allow(31_200) is False  # 重新计时，不当场再试


def test_success_resets_failure_window():
    b = make_breaker()
    for i in range(4):
        b.on_failure(i)
    b.on_success()
    b.on_failure(10_000)
    assert b.state == CLOSED
