"""属性 10：身份不符绝不发信号。

**Property 10: 身份不符绝不发信号**
**Validates: Requirements 3.2, 3.3**

- 进程不存在，或 start_time 与条目不一致（pid 被复用）时，recovery_decide 必须不是 RD_KILL，
  且应为 RD_CLEAR（只清除记录，不发信号）。
- recovery_identity_ok 仅在进程存在且 start_time 一致时为真。
"""
from hypothesis import given, settings, strategies as st

from aimem_logic import (
    RD_CLEAR, RD_KILL, RF_ABSENT, RF_PRESENT,
    entry_st, make_facts, recovery_decide, recovery_identity_ok, u64,
)

# 层级：覆盖后台层(0)、安全层(1)以及非法的更大取值（均不应导致发信号）
tier_st = st.one_of(st.integers(0, 1), st.integers(0, 2**32 - 1))


@st.composite
def case_st(draw):
    """生成 (条目, 事实, now_ms, grace_end_ms)，exist/start_time 与条目的关系随机。"""
    e = draw(entry_st())
    e.tier = draw(tier_st)
    exist = draw(st.sampled_from([RF_ABSENT, RF_PRESENT]))
    # 一致的 start_time 与随机 start_time 各占一半，保证命中"一致"分支
    start = draw(st.one_of(st.just(e.start_time), u64))
    maps = draw(st.integers(0, 2))
    now_ms = draw(u64)
    grace_end = draw(u64)
    return e, make_facts(exist, start, maps), now_ms, grace_end


@settings(max_examples=500, deadline=None)
@given(case_st())
def test_identity_mismatch_never_kills(case):
    e, facts, now_ms, grace_end = case
    ok = recovery_identity_ok(e, facts)
    expected_ok = facts.exist == RF_PRESENT and facts.start_time == e.start_time
    # 身份核对仅在存在且启动时间一致时为真
    assert bool(ok) == expected_ok

    d = recovery_decide(e, facts, now_ms, grace_end)
    if not expected_ok:
        # 身份不符：绝不结束进程，且应清除记录
        assert d != RD_KILL
        assert d == RD_CLEAR
    if d == RD_KILL:
        # 反向：发信号时身份必然相符
        assert ok
