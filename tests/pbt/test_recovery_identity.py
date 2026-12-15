"""Property 10: an identity mismatch never signals.

**Property 10: an identity mismatch never signals**
**Validates: Requirements 3.2, 3.3**

- when the process does not exist, or start_time disagrees with the entry (pid reused), recovery_decide must not be RD_KILL,
  and should be RD_CLEAR (clear the record only, send no signal).
- recovery_identity_ok is true only when the process exists and start_time matches.
"""
from hypothesis import given, settings, strategies as st

from aimem_logic import (
    RD_CLEAR, RD_KILL, RF_ABSENT, RF_PRESENT,
    entry_st, make_facts, recovery_decide, recovery_identity_ok, u64,
)

# tiers: cover background(0), safety(1), and illegal larger values (none should cause a signal)
tier_st = st.one_of(st.integers(0, 1), st.integers(0, 2**32 - 1))


@st.composite
def case_st(draw):
    """generate (entry, facts, now_ms, grace_end_ms), with a random relation of exist/start_time to the entry."""
    e = draw(entry_st())
    e.tier = draw(tier_st)
    exist = draw(st.sampled_from([RF_ABSENT, RF_PRESENT]))
    # half matching start_time and half random, to ensure the "match" branch is hit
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
    # the identity check is true only when it exists and the start time matches
    assert bool(ok) == expected_ok

    d = recovery_decide(e, facts, now_ms, grace_end)
    if not expected_ok:
        # identity mismatch: never terminate the process, and clear the record
        assert d != RD_KILL
        assert d == RD_CLEAR
    if d == RD_KILL:
        # converse: when a signal is sent, identity necessarily matches
        assert ok
