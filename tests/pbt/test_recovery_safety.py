"""Feature: aimem-restart-reclaim, Property 11: 安全层绝不被结束
持有者含安全层条目（tier 为任意非 0 值）时，对任意 facts、宽限期、映射结论（含 RM_ERROR）
与时间点，recovery_decide 都不得返回 RD_KILL；
身份一致时：映射结论为 RM_FREE 返回 RD_CLEAR，其余（RM_HOLDS / RM_ERROR）返回 RD_KEEP；
进程不存在或启动时间不符时返回 RD_CLEAR（同样不发信号）。
**Validates: Requirements 5.1, 5.2, 5.3**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# 非 0 层级：既覆盖合法的安全层 1，也覆盖任意非 0 值（含 2^32-1）
nonzero_tier = st.one_of(st.just(1), st.integers(1, 2**32 - 1))


@st.composite
def case_st(draw):
    """生成 (安全层条目, facts, now_ms, grace_end_ms, 身份是否一致)。"""
    tier = draw(nonzero_tier)
    e = draw(L.entry_st(tier=1))  # 先按合法层级构造，再改写为任意非 0 值
    e.tier = tier
    exist = draw(st.integers(0, 1))
    # 启动时间：一半概率与条目一致，一半随机，保证两种身份结果都被覆盖
    start = draw(st.one_of(st.just(e.start_time), L.u64))
    maps = draw(st.sampled_from([L.RM_FREE, L.RM_HOLDS, L.RM_ERROR]))
    facts = L.make_facts(exist, start, maps)
    now_ms = draw(L.u64)
    # 宽限期终点：覆盖早于、等于、晚于当前时刻的情形
    grace_end = draw(st.one_of(L.u64, st.just(now_ms),
                               st.integers(0, 2**32), st.just(L.U64_MAX)))
    return e, facts, now_ms, grace_end


@settings(max_examples=500, deadline=None)
@given(case_st())
def test_safety_tier_never_killed(case):
    e, facts, now_ms, grace_end = case
    d = L.recovery_decide(e, facts, now_ms, grace_end)
    # 核心性质：安全层绝不返回 KILL，也不会进入宽限等待
    assert d != L.RD_KILL
    assert d != L.RD_WAIT
    present = facts.exist == L.RF_PRESENT
    same = present and facts.start_time == e.start_time
    if not same:
        # 进程不存在或 pid 被复用：清除
        assert d == L.RD_CLEAR
    elif facts.maps == L.RM_FREE:
        assert d == L.RD_CLEAR
    else:
        # RM_HOLDS 或 RM_ERROR：保留
        assert d == L.RD_KEEP


@settings(max_examples=200, deadline=None)
@given(e=L.entry_st(tier=1), start=L.u64, now_ms=L.u64, grace_end=L.u64)
def test_safety_tier_error_mapping_kept(e, start, now_ms, grace_end):
    """映射读取失败（RM_ERROR）且身份一致时，安全层必须保留。"""
    facts = L.make_facts(L.RF_PRESENT, e.start_time, L.RM_ERROR)
    assert L.recovery_decide(e, facts, now_ms, grace_end) == L.RD_KEEP
