"""Feature: aimem-restart-reclaim, Property 4.6: admission counts all old usage
For random accounts (pool/safety_reserved/used_safety/used_bg/legacy[2]/unattr[2]) and a random request,
compare a Python reference implementation against C's recovery_free_bytes and recovery_admit:
  free = pool - (used_safety + used_bg + all legacy + all unattr), saturating at 0;
  background: NOMEM if used_bg + legacy[0] + unattr[0] + bytes > pool - safety_reserved (floor 0), otherwise check free;
  safety: OK if free >= bytes; NOMEM if used_safety + legacy[1] + unattr[1] + bytes > pool; otherwise AGAIN.
Also assert monotonicity: increasing any old usage never turns a refusal into an accept, and free_bytes does not increase.
**Validates: Requirements 2.2, 2.8**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

U64 = L.U64_MAX
TIER_BG, TIER_SAFETY = 0, 1


def sat(x):
    """reference saturation: Python ints never overflow, clamped to 2^64-1 at the end (equivalent to step-by-step saturating addition)."""
    return min(x, U64)


def ref_free(pool, used_safety, used_bg, legacy, unattr):
    used = sat(used_safety + used_bg + sum(legacy) + sum(unattr))
    return 0 if used >= pool else pool - used


def ref_admit(pool, reserved, used_safety, used_bg, legacy, unattr, tier, nbytes):
    freeb = ref_free(pool, used_safety, used_bg, legacy, unattr)
    if tier == TIER_BG:
        cap = pool - reserved if pool > reserved else 0
        bg_used = sat(used_bg + legacy[0] + unattr[0])
        if sat(bg_used + nbytes) > cap:
            return L.RA_NOMEM
        return L.RA_OK if freeb >= nbytes else L.RA_NOMEM
    if freeb >= nbytes:
        return L.RA_OK
    sf_used = sat(used_safety + legacy[1] + unattr[1])
    if sat(sf_used + nbytes) > pool:
        return L.RA_NOMEM
    return L.RA_AGAIN


# value strategy: mix small values (to hit boundaries), medium values, and the full range (to trigger saturation)
small = st.integers(0, 1 << 12)
mid = st.integers(0, 1 << 40)
big = st.one_of(L.u64, st.just(U64), st.just(U64 - 1))
val = st.one_of(small, mid, big)


@st.composite
def acct_st(draw):
    """return the account fields and a request; values near pool are deliberately favored so boundaries are hit often."""
    pool = draw(st.one_of(small, mid, big))
    reserved = draw(st.one_of(val, st.integers(0, pool)))
    us, ub = draw(val), draw(val)
    legacy = (draw(val), draw(val))
    unattr = (draw(val), draw(val))
    tier = draw(st.sampled_from([TIER_BG, TIER_SAFETY, TIER_SAFETY, 2, 7]))  # any non-zero value is treated as safety
    nbytes = draw(st.one_of(val, st.integers(0, pool)))
    return pool, reserved, us, ub, legacy, unattr, tier, nbytes


def mk(pool, reserved, us, ub, legacy, unattr):
    return L.make_acct(pool, reserved, us, ub, legacy, unattr)


@settings(max_examples=500, deadline=None)
@given(acct_st())
def test_free_and_admit_match_reference(case):
    pool, reserved, us, ub, legacy, unattr, tier, nbytes = case
    a = mk(pool, reserved, us, ub, legacy, unattr)
    assert L.recovery_free_bytes(a) == ref_free(pool, us, ub, legacy, unattr)
    assert L.recovery_admit(a, tier, nbytes) == \
        ref_admit(pool, reserved, us, ub, legacy, unattr, tier, nbytes)


# indices of the 4 old-usage fields: legacy[0], legacy[1], unattr[0], unattr[1]
@settings(max_examples=500, deadline=None)
@given(acct_st(), st.integers(0, 3), val)
def test_monotonic_in_legacy(case, which, delta):
    pool, reserved, us, ub, legacy, unattr, tier, nbytes = case
    leg, una = list(legacy), list(unattr)
    tgt = leg if which < 2 else una
    idx = which % 2
    tgt[idx] = sat(tgt[idx] + delta)  # increase one old-usage field (saturating)
    a0 = mk(pool, reserved, us, ub, legacy, unattr)
    a1 = mk(pool, reserved, us, ub, tuple(leg), tuple(una))
    # free_bytes does not increase
    assert L.recovery_free_bytes(a1) <= L.recovery_free_bytes(a0)
    # strictness order OK < AGAIN < NOMEM (lenient to strict): more usage can only make the result stricter
    rank = {L.RA_OK: 0, L.RA_AGAIN: 1, L.RA_NOMEM: 2}
    r0 = rank[L.recovery_admit(a0, tier, nbytes)]
    r1 = rank[L.recovery_admit(a1, tier, nbytes)]
    assert r1 >= r0, "admission result became more lenient after increasing old usage"
    # explicit assertion: a refusal never becomes an accept
    if L.recovery_admit(a0, tier, nbytes) != L.RA_OK:
        assert L.recovery_admit(a1, tier, nbytes) != L.RA_OK
