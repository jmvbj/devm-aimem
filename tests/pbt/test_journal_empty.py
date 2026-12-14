"""Feature: aimem-restart-reclaim, Property 14: 空日志等于无此功能
(a) jnl_init 后的空日志（以及写入若干条目后又全部清除的日志）解码为：
    header_ok=1、无条目、legacy 与 unattributed 全 0、ncorrupt=0、丢失计数不变。
(b) 旧占用（legacy/unattr）全 0 时，recovery_free_bytes / recovery_admit 与
    "无旧占用"的原有逻辑参考实现对随机账目完全一致。
**Validates: Requirements 7.4**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

MASK = L.U64_MAX
# 池容量：随机、极小、极大
cap_st = st.one_of(st.integers(0, 2**40), st.integers(0, MASK),
                   st.sampled_from([0, 1, MASK]))
# 字节数：混合小值、巨大值、边界值（覆盖饱和）
amt_st = st.one_of(st.integers(0, 2**40), st.integers(0, MASK),
                   st.sampled_from([0, 1, 2**63, MASK]))
lost_st = st.integers(0, 2**32 - 1)


def _assert_empty(s, lost):
    assert s.header_ok == 1
    assert s.nentries == 0
    assert s.ncorrupt == 0
    assert s.lost_count == lost
    assert list(s.legacy) == [0, 0]
    assert list(s.unattributed) == [0, 0]


@settings(max_examples=300, deadline=None)
@given(cap=cap_st, lost=lost_st)
def test_fresh_init_is_empty(cap, lost):
    """刚 jnl_init 的日志解码为空，任意池容量。"""
    _assert_empty(L.decode(L.new_file(lost), cap), lost)


@settings(max_examples=200, deadline=None)
@given(state=L.state_st(max_entries=24), cap=cap_st, lost=lost_st)
def test_all_cleared_is_empty(state, cap, lost):
    """写入随机条目后全部清除，等价于空日志。"""
    f = L.new_file(lost)
    for slot, e in state.items():
        L.put(f, slot, e)
    for slot in state:
        L.clear(f, slot)
    _assert_empty(L.decode(f, cap), lost)


def _sat(a, b):
    return min(a + b, MASK)


def ref_free(pool, used_safety, used_bg):
    """原有逻辑：无旧占用时的剩余字节（饱和加法）。"""
    used = _sat(used_safety, used_bg)
    return 0 if used >= pool else pool - used


def ref_admit(pool, reserved, used_safety, used_bg, tier, nbytes):
    """原有逻辑：used_safety+used_bg 对照 pool 与 safety_reserved。"""
    freeb = ref_free(pool, used_safety, used_bg)
    if tier == 0:  # 后台层
        bg_cap = pool - reserved if pool > reserved else 0
        if _sat(used_bg, nbytes) > bg_cap:
            return L.RA_NOMEM
        return L.RA_OK if freeb >= nbytes else L.RA_NOMEM
    if freeb >= nbytes:
        return L.RA_OK
    if _sat(used_safety, nbytes) > pool:
        return L.RA_NOMEM
    return L.RA_AGAIN


@settings(max_examples=500, deadline=None)
@given(pool=cap_st, reserved=cap_st, us=amt_st, ub=amt_st,
       tier=st.integers(0, L.JNL_TIERS - 1), nbytes=amt_st)
def test_zero_legacy_matches_reference(pool, reserved, us, ub, tier, nbytes):
    """旧占用全 0 时，剩余量与准入结果和无旧占用的参考实现一致。"""
    a = L.make_acct(pool, reserved, us, ub, legacy=(0, 0), unattr=(0, 0))
    assert L.recovery_free_bytes(a) == ref_free(pool, us, ub)
    assert L.recovery_admit(a, tier, nbytes) == ref_admit(pool, reserved, us, ub, tier, nbytes)


@settings(max_examples=200, deadline=None)
@given(state=L.state_st(max_entries=12), pool=cap_st, reserved=cap_st,
       us=amt_st, ub=amt_st, tier=st.integers(0, L.JNL_TIERS - 1), nbytes=amt_st)
def test_cleared_journal_feeds_reference(state, pool, reserved, us, ub, tier, nbytes):
    """端到端：清空日志解码得到的旧占用填入账目，结果仍与参考实现一致。"""
    f = L.new_file()
    for slot, e in state.items():
        L.put(f, slot, e)
    for slot in state:
        L.clear(f, slot)
    s = L.decode(f, pool)
    a = L.make_acct(pool, reserved, us, ub, legacy=tuple(s.legacy),
                    unattr=tuple(s.unattributed))
    assert L.recovery_free_bytes(a) == ref_free(pool, us, ub)
    assert L.recovery_admit(a, tier, nbytes) == ref_admit(pool, reserved, us, ub, tier, nbytes)
