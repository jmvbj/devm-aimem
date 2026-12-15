"""Pure decision functions for the PCI BAR journal-corruption guard (recovery.h: rc_bar_guard_active / rc_bar_block_class / rc_bar_audit_allow).
Properties:
  1. the guard is active <=> lost_unacked is non-zero or unattr[0] | unattr[1] is non-zero (i.e. unattr[0] + unattr[1] > 0);
  2. block fate: a claimed block (idx < 64 with its bitmap bit set) is always OLD; other blocks are FREE when the guard is off and UNK when on;
     no block is judged FREE while the guard is on (a block that cannot be confirmed free is never returned to the pool);
  3. audit rate limit: always allowed when none was ever written (last = 0); otherwise iff now >= last and now - last >= interval.
**Validates: the journal-corruption guard (the unattr + lost_unacked condition, block fate, audit rate limit)**
"""
import ctypes
from hypothesis import given, settings, strategies as st
import aimem_logic as L

U64 = L.U64_MAX
val = st.one_of(st.just(0), st.integers(0, 1 << 12), L.u64)


def guard(un, lost):
    arr = (ctypes.c_uint64 * 2)(*un)
    return L.lib.rc_bar_guard_active(ctypes.byref(arr), lost)


@settings(max_examples=500, deadline=None)
@given(st.tuples(val, val), st.integers(0, 1))
def test_guard_condition(un, lost):
    expect = 1 if (lost or un[0] > 0 or un[1] > 0) else 0
    assert guard(un, lost) == expect
    # even if the unattr sum overflows 64 bits it must not be missed: active if either term is non-zero
    if un[0] + un[1] > U64:
        assert guard(un, 0) == 1


def test_guard_null_unattr():
    assert L.lib.rc_bar_guard_active(None, 0) == 0
    assert L.lib.rc_bar_guard_active(None, 1) == 1


@settings(max_examples=500, deadline=None)
@given(st.integers(0, 200), L.u64, st.integers(0, 1))
def test_block_class(idx, held, g):
    c = L.lib.rc_bar_block_class(idx, held, g)
    if idx < 64 and (held >> idx) & 1:
        assert c == L.RC_BLK_OLD
    elif g:
        assert c == L.RC_BLK_UNK
    else:
        assert c == L.RC_BLK_FREE
    if g:
        assert c != L.RC_BLK_FREE


@settings(max_examples=500, deadline=None)
@given(val, val, val)
def test_audit_allow(last, now, interval):
    got = L.lib.rc_bar_audit_allow(last, now, interval)
    if last == 0:
        assert got == 1
    elif now < last:
        assert got == 0
    else:
        assert got == (1 if now - last >= interval else 0)
