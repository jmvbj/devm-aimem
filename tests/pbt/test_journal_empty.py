"""Feature: aimem-restart-reclaim, Property 14: an empty journal behaves as if the feature were absent
(a) an empty journal after jnl_init (and one where entries were written then all cleared) decodes to:
    header_ok=1, no entries, legacy and unattributed all 0, ncorrupt=0, loss count unchanged.
(b) when old usage (legacy/unattr) is all 0, recovery_free_bytes / recovery_admit match
    the "no old usage" original-logic reference implementation exactly, over random accounts.
**Validates: Requirements 7.4**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

MASK = L.U64_MAX
# pool capacity: random, tiny, huge
cap_st = st.one_of(st.integers(0, 2**40), st.integers(0, MASK),
                   st.sampled_from([0, 1, MASK]))
# byte counts: mix small, huge, and boundary values (covering saturation)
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
    """a just-jnl_initd journal decodes to empty, for any pool capacity."""
    _assert_empty(L.decode(L.new_file(lost), cap), lost)


@settings(max_examples=200, deadline=None)
@given(state=L.state_st(max_entries=24), cap=cap_st, lost=lost_st)
def test_all_cleared_is_empty(state, cap, lost):
    """writing random entries then clearing them all is equivalent to an empty journal."""
    f = L.new_file(lost)
    for slot, e in state.items():
        L.put(f, slot, e)
    for slot in state:
        L.clear(f, slot)
    _assert_empty(L.decode(f, cap), lost)


def _sat(a, b):
    return min(a + b, MASK)


def ref_free(pool, used_safety, used_bg):
    """original logic: free bytes with no old usage (saturating addition)."""
    used = _sat(used_safety, used_bg)
    return 0 if used >= pool else pool - used


def ref_admit(pool, reserved, used_safety, used_bg, tier, nbytes):
    """original logic: used_safety+used_bg against pool and safety_reserved."""
    freeb = ref_free(pool, used_safety, used_bg)
    if tier == 0:  # background tier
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
    """with old usage all 0, free space and the admission result match the no-old-usage reference."""
    a = L.make_acct(pool, reserved, us, ub, legacy=(0, 0), unattr=(0, 0))
    assert L.recovery_free_bytes(a) == ref_free(pool, us, ub)
    assert L.recovery_admit(a, tier, nbytes) == ref_admit(pool, reserved, us, ub, tier, nbytes)


@settings(max_examples=200, deadline=None)
@given(state=L.state_st(max_entries=12), pool=cap_st, reserved=cap_st,
       us=amt_st, ub=amt_st, tier=st.integers(0, L.JNL_TIERS - 1), nbytes=amt_st)
def test_cleared_journal_feeds_reference(state, pool, reserved, us, ub, tier, nbytes):
    """end to end: feed the old usage decoded from an empty journal into the accounts; the result still matches the reference."""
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
