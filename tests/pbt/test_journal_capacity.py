"""Feature: aimem-restart-reclaim, Property 7: the sum of old usage does not exceed pool capacity
For any byte counts (including huge forged values near 2^64), unattributed, corruption mix, and a random pool capacity,
after jnl_decode, legacy[0]+legacy[1]+unattr[0]+unattr[1] <= pool capacity, with no 64-bit integer wrap-around.
**Validates: Requirements 2.13**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# byte-count strategy beyond 2^40: mix small values, values above 2^40, and forged values near 2^64
big_bytes = st.one_of(
    st.integers(0, 2**40),
    st.integers(2**40, 2**63),
    st.integers(L.U64_MAX - 2**20, L.U64_MAX),
    st.sampled_from([0, 1, 2**63, L.U64_MAX]),
)
# pool capacity: random, tiny, huge
cap_st = st.one_of(
    st.integers(0, 2**40),
    st.integers(0, L.U64_MAX),
    st.sampled_from([0, 1, L.U64_MAX]),
)
ua_st = st.one_of(big_bytes, st.integers(0, L.U64_MAX))

BYTES_OFF = L.JnlEntry.bytes.offset


def _corrupt_both(f, slots):
    """flip the first byte of the bytes field in both copies of the given slot, so both checksums fail."""
    b = L.file_bytes(f)
    for slot in slots:
        for c in (0, 1):
            b[L.entry_offset(c, slot) + BYTES_OFF] ^= 0xFF
    return L.file_from_bytes(b)


@st.composite
def scenario_st(draw):
    state = draw(L.state_st(max_entries=24, bytes_st=big_bytes))
    ua = (draw(ua_st), draw(ua_st))
    bad = set()
    if state:
        bad = draw(st.sets(st.sampled_from(sorted(state)), max_size=len(state)))
    return state, ua, bad, draw(cap_st)


@settings(max_examples=300, deadline=None)
@given(scenario_st())
def test_legacy_sum_within_pool_capacity(sc):
    state, ua, bad, cap = sc
    f = _corrupt_both(L.build_file(state, ua), bad)
    s = L.decode(f, cap)
    assert s.header_ok == 1
    vals = [s.legacy[0], s.legacy[1], s.unattributed[0], s.unattributed[1]]
    # Python ints do not wrap: the exact sum must not exceed pool capacity
    assert sum(vals) <= cap, (vals, cap)
    # compare against the untruncated result: capacity is consumed in order, nothing appears from nowhere, no wrap-around
    full = L.decode(f, L.U64_MAX)
    raw = [full.legacy[0], full.legacy[1], full.unattributed[0], full.unattributed[1]]
    remain = cap
    for got, want in zip(vals, raw):
        exp = min(want, remain)
        assert got == exp, (vals, raw, cap)
        remain -= exp
    # with capacity 2^64-1, old usage = the saturating sum of readable entries' per-tier bytes, still bounded by the total cap
    remain = L.U64_MAX
    for t in range(L.JNL_TIERS):
        raw_t = min(sum(e.bytes for k, e in state.items() if k not in bad and e.tier == t), L.U64_MAX)
        exp = min(raw_t, remain)
        assert full.legacy[t] == exp, (t, full.legacy[t], exp)
        remain -= exp
    assert s.ncorrupt == len(bad)
