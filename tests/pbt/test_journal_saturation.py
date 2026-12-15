"""Regression test: jnl_refresh_header summing entry bytes must saturate, not wrap.
The bug: several forged huge byte counts in one tier (e.g. 2^63+5 and 2^63+7) summed and wrapped to 12,
under-counting the header total_bytes, so corrupting one entry then under-counted unattributed.
**Validates: Requirements 2.13**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

BYTES_OFF = L.JnlEntry.bytes.offset
MASK = L.U64_MAX

# mostly huge values: many byte counts near or above 2^63, so same-tier sums easily overflow
huge_bytes = st.one_of(
    st.integers(2**62, MASK),
    st.integers(MASK - 2**20, MASK),
    st.sampled_from([2**63, 2**63 + 5, 2**63 + 7, MASK]),
    st.integers(0, 2**40),
)


def _corrupt_both(f, slots):
    """flip the first byte of the bytes field in both copies of the given slot, so both checksums fail."""
    b = L.file_bytes(f)
    for slot in slots:
        for c in (0, 1):
            b[L.entry_offset(c, slot) + BYTES_OFF] ^= 0xFF
    return L.file_from_bytes(b)


def _sat(vals):
    return min(sum(vals), MASK)


def test_counterexample_two_entries_wrap():
    """fixed counterexample: 2^63+5 and 2^63+7 in one tier, corrupt the latter, total_bytes must not wrap to 12."""
    state = {
        0: L.make_entry(tier=0, bytes_=2**63 + 5),
        1: L.make_entry(tier=0, bytes_=2**63 + 7),
    }
    f = L.build_file(state)
    # the header total_bytes must saturate to 2^64-1, not wrap to 12
    assert f.copy[0].hdr.total_bytes[0] == MASK
    assert f.copy[1].hdr.total_bytes[0] == MASK
    g = _corrupt_both(f, {1})
    s = L.decode(g, MASK)
    assert s.ncorrupt == 1
    assert s.legacy[0] == 2**63 + 5
    # unattributed = saturated total - readable bytes, and non-zero (under-counted as 0 before the fix)
    assert s.unattributed[0] == MASK - (2**63 + 5)


@st.composite
def scenario_st(draw):
    state = draw(L.state_st(max_entries=24, bytes_st=huge_bytes))
    bad = set()
    if state:
        bad = draw(st.sets(st.sampled_from(sorted(state)), max_size=len(state)))
    return state, bad


@settings(max_examples=300, deadline=None)
@given(scenario_st())
def test_total_bytes_saturates_and_unattributed_not_underestimated(sc):
    state, bad = sc
    f = L.build_file(state)
    # the header total_bytes equals the saturating sum of each tier's valid-entry bytes (both copies agree)
    for t in range(L.JNL_TIERS):
        want = _sat([e.bytes for e in state.values() if e.tier == t])
        for c in (0, 1):
            if state:
                assert f.copy[c].hdr.total_bytes[t] == want, (t, c)
    g = _corrupt_both(f, bad)
    s = L.decode(g, MASK)
    assert s.ncorrupt == len(bad)
    # expected: legacy is the saturating sum of readable entries; ua = saturated total - legacy (only when corrupt entries exist)
    legacy, ua = [], []
    for t in range(L.JNL_TIERS):
        tot = _sat([e.bytes for e in state.values() if e.tier == t])
        lg = _sat([e.bytes for k, e in state.items() if k not in bad and e.tier == t])
        legacy.append(lg)
        ua.append(_sat([0, tot - lg]) if bad and tot > lg else 0)
    # with capacity 2^64-1, truncate in the order legacy0, legacy1, ua0, ua1
    remain = MASK
    got = [s.legacy[0], s.legacy[1], s.unattributed[0], s.unattributed[1]]
    for g_, w_ in zip(got, legacy + ua):
        exp = min(w_, remain)
        assert g_ == exp, (got, legacy, ua)
        remain -= exp
