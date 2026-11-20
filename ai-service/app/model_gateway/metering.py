"""model_gateway/metering.py — 按 household 计量与预算熔断

为什么语音一定要按户计量（技术方案 §5.4）：一句 5s 的音频，供应商按秒计费，
但滥用成本对我们来说是线性的、对滥用者几乎为零。更要紧的是「一次误配置的
设备无限重试」会在一夜之间烧掉一个月预算 —— 按户日预算能在这种事发生的
第一个小时就挡住。

两个维度，都必要：
    - **频率**（60s 内 30 次）：挡住「设备陷入重试风暴」；
    - **用量**（每日音频总毫秒）：挡住「有人写脚本刷」。

实现是进程内内存（单实例）。多副本时每个副本各有一份上限，实际额度是
副本数 × 配置值 —— 这是刻意的取舍：本期 ai-service 单副本，引入 Redis 只为
一个计数器不值得；真要多副本时这里换成 Redis 的 `INCRBY` 即可，接口不变。
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field


@dataclass
class Metering:
    """滑动窗口频率 + 每日用量预算。

    时间一律由调用方传入（`now_ms`），与 circuit.py 同一纪律：可测、无隐式时钟。
    """

    window_ms: int = 60_000
    window_calls: int = 30
    daily_audio_budget_ms: int = 600_000

    # household_id -> 调用时刻（毫秒）
    _calls: dict[str, deque[int]] = field(default_factory=dict)
    # household_id -> 当日累计音频毫秒
    _spent: dict[str, int] = field(default_factory=dict)
    # household_id -> 计入的「日」（UTC 日序号），跨天自动清零
    _day: dict[str, int] = field(default_factory=dict)

    @staticmethod
    def _day_of(now_ms: int) -> int:
        return now_ms // 86_400_000

    def check(self, household_id: str, now_ms: int) -> None:
        """调用前自检：超频或超预算时抛 ``QuotaExceeded``。

        Raises:
            QuotaExceeded: 该 household 本次调用不被允许（含剩余额度）。
        """
        day = self._day_of(now_ms)
        if self._day.get(household_id) != day:
            # 跨天：清用量（频率窗口不受影响，它本来就只看最近 60s）
            self._day[household_id] = day
            self._spent[household_id] = 0

        if self.budget_left(household_id, now_ms) <= 0:
            raise QuotaExceeded(
                f"今日语音额度已用尽（{self.daily_audio_budget_ms}ms）",
                retry_after_s=_seconds_until_next_day(now_ms),
            )

        calls = self._calls.setdefault(household_id, deque())
        cutoff = now_ms - self.window_ms
        while calls and calls[0] <= cutoff:
            calls.popleft()
        if len(calls) >= self.window_calls:
            raise QuotaExceeded(
                f"语音调用过于频繁（{self.window_calls} 次 / {self.window_ms // 1000}s）",
                retry_after_s=max(1, (calls[0] + self.window_ms - now_ms) // 1000),
            )
        calls.append(now_ms)

    def charge(self, household_id: str, audio_ms: int, now_ms: int) -> None:
        """调用成功后记账（按音频毫秒，不按请求数：长音频更贵）。"""
        day = self._day_of(now_ms)
        if self._day.get(household_id) != day:
            self._day[household_id] = day
            self._spent[household_id] = 0
        self._spent[household_id] = self._spent.get(household_id, 0) + max(0, audio_ms)

    def budget_left(self, household_id: str, now_ms: int) -> float:
        """剩余额度比例（1.0 = 满，0.0 = 用尽）。负值不外泄。"""
        if self.daily_audio_budget_ms <= 0:
            return 1.0
        spent = self._spent.get(household_id, 0) if self._day.get(household_id) == self._day_of(now_ms) else 0
        return max(0.0, 1.0 - spent / self.daily_audio_budget_ms)


class QuotaExceeded(Exception):
    """户级配额超限。``retry_after_s`` 会进响应体，便于客户端退避。"""

    def __init__(self, message: str, retry_after_s: int = 60) -> None:
        super().__init__(message)
        self.message = message
        self.retry_after_s = retry_after_s


def _seconds_until_next_day(now_ms: int) -> int:
    """到下一个 UTC 日还有多少秒（用于 Retry-After 语义）。"""
    ms_into_day = now_ms % 86_400_000
    return max(1, (86_400_000 - ms_into_day) // 1000)
