"""model_gateway/circuit.py — 熔断器（**纯逻辑**：时间由调用方传入）

为什么要纯逻辑：熔断的三个状态机（关闭 → 打开 → 半开）最容易写错的地方是
「时间边界」—— 29.9s 时该不该放行、打开期间的成功要不要重置计数。把 `now_ms`
变成参数，这些边界就能在 pytest 里逐个断言，而不必 sleep 30 秒。

为什么需要熔断：供应商挂掉时，每个请求都要等满 2500ms 超时才返回。用户每分钟
重喊一次，后端就每分钟挂 2.5 秒的线程；熔断打开后立即失败（502），把一个
「慢失败」变成「快失败」，设备侧的 6.5s 预算才守得住。
"""

from __future__ import annotations

from dataclasses import dataclass, field

CLOSED = "closed"
OPEN = "open"
HALF_OPEN = "half_open"


@dataclass
class CircuitBreaker:
    """滑动窗口计数式熔断器。

    Args:
        fail_threshold: 窗口内失败多少次算「挂了」
        window_ms: 统计窗口
        open_ms: 打开后多久允许试探一次（半开）

    契约：
        - 关闭态：`allow()` 恒真；失败累计到阈值即打开；
        - 打开态：`allow()` 恒假，直到 `open_ms` 过去；
        - 半开：放行**一个**请求试探（调用 `allow()` 后立即回到打开计时），
          成功 `on_success()` 关闭，失败 `on_failure()` 重新打开。
    """

    fail_threshold: int = 5
    window_ms: int = 30_000
    open_ms: int = 30_000
    _failures: list[int] = field(default_factory=list)
    _opened_at: int = 0
    _half_open: bool = False

    @property
    def state(self) -> str:
        if self._opened_at == 0:
            return CLOSED
        return HALF_OPEN if self._half_open else OPEN

    def allow(self, now_ms: int) -> bool:
        """是否放行这次调用。半开时放行一次（并把状态推进到「等结果」）。"""
        if self._opened_at == 0:
            return True
        if now_ms - self._opened_at < self.open_ms:
            return False
        # 打开期已过：进入半开，放这一个过去试探；结果由 on_success/on_failure 决定
        self._half_open = True
        self._opened_at = now_ms
        return True

    def on_success(self) -> None:
        """一次成功：完全关闭，清空失败窗口。"""
        self._failures.clear()
        self._opened_at = 0
        self._half_open = False

    def on_failure(self, now_ms: int) -> None:
        """一次失败：记进窗口；半开态的失败立即重新打开（不等阈值）。"""
        if self._half_open:
            # 试探失败 = 供应商还没恢复。立刻重新计时，不要每来一个请求就试一次
            self._opened_at = now_ms
            self._half_open = False
            return

        self._failures.append(now_ms)
        cutoff = now_ms - self.window_ms
        # 滑出窗口的失败不再计数（列表很短，顺序弹出即可）
        while self._failures and self._failures[0] <= cutoff:
            self._failures.pop(0)

        if len(self._failures) >= self.fail_threshold and self._opened_at == 0:
            self._opened_at = now_ms
            self._half_open = False

    def failure_count(self, now_ms: int) -> int:
        """当前窗口内的失败次数（给日志与测试用）。"""
        cutoff = now_ms - self.window_ms
        return sum(1 for t in self._failures if t > cutoff)
