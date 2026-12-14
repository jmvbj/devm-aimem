"""Feature: aimem-restart-reclaim, Property 12: 后台层按宽限期与映射事实决定
任意后台层、身份一致（进程存在且启动时间相同）的条目：
  now < 宽限期截止        -> RD_WAIT
  now >= 截止，maps=FREE  -> RD_CLEAR
  now >= 截止，maps=HOLDS 或 ERROR -> RD_KILL
并含边界：now 恰好等于截止时刻时已到期（不再等待）。
**Validates: Requirements 4.1, 4.3, 4.4, 4.7**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

BACKGROUND = 0  # AIMEM_TIER_BACKGROUND / RC_TIER_BACKGROUND


def ref_decide(now, grace_end, maps):
    """Python 参考决策表（仅覆盖后台层且身份一致的情形）。"""
    if now < grace_end:
        return L.RD_WAIT
    if maps == L.RM_FREE:
        return L.RD_CLEAR
    return L.RD_KILL  # RM_HOLDS 或 RM_ERROR


@st.composite
def time_pair_st(draw):
    """生成 (now, grace_end)：随机、极值，以及围绕截止时刻 -2..+2 的边界。"""
    grace_end = draw(st.one_of(st.integers(0, L.U64_MAX),
                               st.sampled_from([0, 1, L.U64_MAX - 1, L.U64_MAX])))
    mode = draw(st.integers(0, 2))
    if mode == 0:
        now = draw(st.integers(0, L.U64_MAX))
    elif mode == 1:
        now = grace_end + draw(st.integers(-2, 2))
        now = min(max(now, 0), L.U64_MAX)
    else:
        now = draw(st.sampled_from([0, 1, L.U64_MAX]))
    return now, grace_end


@st.composite
def bg_case_st(draw):
    """后台层条目 + 身份一致的事实（exist=PRESENT 且 start_time 相同）。"""
    e = draw(L.entry_st(tier=BACKGROUND))
    maps = draw(st.integers(0, 2))
    facts = L.make_facts(L.RF_PRESENT, e.start_time, maps)
    now, grace_end = draw(time_pair_st())
    return e, facts, now, grace_end, maps


@settings(max_examples=500, deadline=None)
@given(bg_case_st())
def test_background_decision_matches_table(case):
    e, facts, now, grace_end, maps = case
    got = L.recovery_decide(e, facts, now, grace_end)
    assert got == ref_decide(now, grace_end, maps), (
        f"now={now} grace_end={grace_end} maps={maps} got={got}")


@settings(max_examples=300, deadline=None)
@given(bg_case_st())
def test_boundary_exactly_at_grace_end(case):
    """now == 截止时刻：宽限期已结束，FREE 清除，其余结束进程。"""
    e, facts, _now, grace_end, maps = case
    got = L.recovery_decide(e, facts, grace_end, grace_end)
    assert got == (L.RD_CLEAR if maps == L.RM_FREE else L.RD_KILL)
    if grace_end > 0:  # 差一毫秒仍在宽限期内
        assert L.recovery_decide(e, facts, grace_end - 1, grace_end) == L.RD_WAIT