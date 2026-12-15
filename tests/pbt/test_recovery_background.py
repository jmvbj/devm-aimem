"""Feature: aimem-restart-reclaim, Property 12: the background tier decides by grace period and mapping facts
For any background-tier entry with matching identity (the process exists and the start time is the same):
  now < grace-period end      -> RD_WAIT
  now >= end, maps=FREE       -> RD_CLEAR
  now >= end, maps=HOLDS or ERROR -> RD_KILL
Includes the boundary: when now exactly equals the end time it has expired (no more waiting).
**Validates: Requirements 4.1, 4.3, 4.4, 4.7**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

BACKGROUND = 0  # AIMEM_TIER_BACKGROUND / RC_TIER_BACKGROUND


def ref_decide(now, grace_end, maps):
    """Python reference decision table (covers only the background tier with matching identity)."""
    if now < grace_end:
        return L.RD_WAIT
    if maps == L.RM_FREE:
        return L.RD_CLEAR
    return L.RD_KILL  # RM_HOLDS or RM_ERROR


@st.composite
def time_pair_st(draw):
    """generate (now, grace_end): random, extreme, and boundary values -2..+2 around the end time."""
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
    """a background-tier entry + matching-identity facts (exist=PRESENT and the same start_time)."""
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
    """now == end time: the grace period is over, FREE clears, the rest terminate the process."""
    e, facts, _now, grace_end, maps = case
    got = L.recovery_decide(e, facts, grace_end, grace_end)
    assert got == (L.RD_CLEAR if maps == L.RM_FREE else L.RD_KILL)
    if grace_end > 0:  # one millisecond earlier is still within the grace period
        assert L.recovery_decide(e, facts, grace_end - 1, grace_end) == L.RD_WAIT