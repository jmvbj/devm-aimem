"""Feature: aimem-restart-reclaim, Property 11: the safety tier is never terminated
When a holder has a safety-tier entry (tier any non-zero value), for any facts, grace period, mapping outcome (including RM_ERROR),
and time, recovery_decide must never return RD_KILL;
with matching identity: RM_FREE returns RD_CLEAR, the rest (RM_HOLDS / RM_ERROR) return RD_KEEP;
when the process does not exist or the start time mismatches, it returns RD_CLEAR (also no signal).
**Validates: Requirements 5.1, 5.2, 5.3**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# non-zero tiers: cover the valid safety tier 1 and any non-zero value (including 2^32-1)
nonzero_tier = st.one_of(st.just(1), st.integers(1, 2**32 - 1))


@st.composite
def case_st(draw):
    """generate (safety-tier entry, facts, now_ms, grace_end_ms, whether identity matches)."""
    tier = draw(nonzero_tier)
    e = draw(L.entry_st(tier=1))  # build with a valid tier first, then overwrite with any non-zero value
    e.tier = tier
    exist = draw(st.integers(0, 1))
    # start time: half the time matching the entry, half random, to cover both identity outcomes
    start = draw(st.one_of(st.just(e.start_time), L.u64))
    maps = draw(st.sampled_from([L.RM_FREE, L.RM_HOLDS, L.RM_ERROR]))
    facts = L.make_facts(exist, start, maps)
    now_ms = draw(L.u64)
    # grace-period end: cover before, at, and after the current time
    grace_end = draw(st.one_of(L.u64, st.just(now_ms),
                               st.integers(0, 2**32), st.just(L.U64_MAX)))
    return e, facts, now_ms, grace_end


@settings(max_examples=500, deadline=None)
@given(case_st())
def test_safety_tier_never_killed(case):
    e, facts, now_ms, grace_end = case
    d = L.recovery_decide(e, facts, now_ms, grace_end)
    # core property: the safety tier never returns KILL and never enters a grace wait
    assert d != L.RD_KILL
    assert d != L.RD_WAIT
    present = facts.exist == L.RF_PRESENT
    same = present and facts.start_time == e.start_time
    if not same:
        # process gone or pid reused: clear
        assert d == L.RD_CLEAR
    elif facts.maps == L.RM_FREE:
        assert d == L.RD_CLEAR
    else:
        # RM_HOLDS or RM_ERROR: keep
        assert d == L.RD_KEEP


@settings(max_examples=200, deadline=None)
@given(e=L.entry_st(tier=1), start=L.u64, now_ms=L.u64, grace_end=L.u64)
def test_safety_tier_error_mapping_kept(e, start, now_ms, grace_end):
    """when the mapping read fails (RM_ERROR) with matching identity, the safety tier must be kept."""
    facts = L.make_facts(L.RF_PRESENT, e.start_time, L.RM_ERROR)
    assert L.recovery_decide(e, facts, now_ms, grace_end) == L.RD_KEEP
