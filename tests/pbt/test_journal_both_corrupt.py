"""Feature: aimem-restart-reclaim, Property 5: an entry corrupt in both copies only becomes unattributed old usage
After writing a random state, corrupt both copy A and B of a random subset of entries (content kept non-zero so they are not taken as empty slots),
after jnl_decode:
  - these entries do not appear in the output entries (so they never become a terminable holder);
  - ncorrupt equals the number corrupted;
  - unattributed[t] = the header's original unattributed[t] + the bytes of the corrupted entries in tier t
    (i.e. the header total_bytes minus the readable sum), then truncated to pool capacity.
**Validates: Requirements 2.6, 2.7**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# a field covered by the crc whose corruption keeps the entry non-zero (offset from the ctypes struct definition)
_FIELDS = ["valid", "kind", "seq", "generation", "pid", "tier",
           "start_time", "bytes", "nobj", "blockmap", "crc"]


def _field_span(name):
    d = getattr(L.JnlEntry, name)
    return d.offset, d.size


@st.composite
def case_st(draw):
    """generate (state, initial unattributed, corruption plan: slot -> each copys (field, bit index))."""
    state = draw(L.state_st(max_entries=24))
    ua = draw(st.tuples(L.small_bytes, L.small_bytes))
    slots = sorted(state)
    bad = draw(st.lists(st.sampled_from(slots), unique=True)) if slots else []
    plan = {}
    for s in bad:
        plan[s] = [(draw(st.sampled_from(_FIELDS)), draw(st.integers(0, 63)))
                   for _ in range(2)]
    return state, ua, plan


def _corrupt(f, slot, copy, field, bit):
    """flip one bit in the given field (bit index modulo the field width), modifying f in place."""
    off, size = _field_span(field)
    b = bit % (size * 8)
    raw = L.file_bytes(f)
    raw[L.entry_offset(copy, slot) + off + b // 8] ^= 1 << (b % 8)
    g = L.file_from_bytes(raw)
    L.ctypes.memmove(L.ctypes.byref(f), L.ctypes.byref(g), L.SIZEOF_FILE)


def _expected(state, ua, bad, cap):
    """reference model: truncate to pool capacity in the order legacy[0], legacy[1], unattr[0], unattr[1]."""
    leg = [0, 0]
    una = [ua[0], ua[1]]
    for s, e in state.items():
        if s in bad:
            una[e.tier] += e.bytes
        else:
            leg[e.tier] += e.bytes
    out = []
    for x in (leg[0], leg[1], una[0], una[1]):
        v = min(x, cap)
        cap -= v
        out.append(v)
    return out[0:2], out[2:4]


def _build_corrupted(state, ua, plan):
    f = L.build_file(state, ua=ua)
    for s, ops in plan.items():
        for copy, (field, bit) in enumerate(ops):
            _corrupt(f, s, copy, field, bit)
    raw = L.file_bytes(f)
    for s in plan:
        for copy in range(2):
            o = L.entry_offset(copy, s)
            # keep content non-zero (otherwise it is seen as an empty slot, outside this property's scope)
            assert any(raw[o:o + L.SIZEOF_ENTRY])
    return f


@settings(max_examples=300, deadline=None)
@given(case=case_st())
def test_both_corrupt_to_unattributed(case):
    """Property 5: with ample pool capacity, corrupt entries are not output and ncorrupt and unattributed match exactly."""
    state, ua, plan = case
    f = _build_corrupted(state, ua, plan)
    s = L.decode(f)
    assert s.header_ok == 1
    got = L.summary_entries(s)
    want = {k: L.entry_key(v) for k, v in state.items() if k not in plan}
    assert got == want
    assert s.ncorrupt == len(plan)
    leg, una = _expected(state, ua, set(plan), L.U64_MAX)
    for t in range(L.JNL_TIERS):
        assert s.legacy[t] == leg[t]
        assert s.unattributed[t] == una[t]


@settings(max_examples=300, deadline=None)
@given(case=case_st(), cap=st.integers(0, 2**41))
def test_both_corrupt_with_pool_truncation(case, cap):
    """Property 5: with pool-capacity truncation, unattributed still matches the reference model and the total does not exceed capacity."""
    state, ua, plan = case
    f = _build_corrupted(state, ua, plan)
    s = L.decode(f, cap)
    assert s.ncorrupt == len(plan)
    assert set(L.summary_entries(s)) == set(state) - set(plan)
    leg, una = _expected(state, ua, set(plan), cap)
    for t in range(L.JNL_TIERS):
        assert s.legacy[t] == leg[t]
        assert s.unattributed[t] == una[t]
    assert sum(s.legacy) + sum(s.unattributed) <= cap
