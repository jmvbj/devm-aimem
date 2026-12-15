"""Feature: aimem-restart-reclaim, Property 1: journal encode/decode round-trip

For any set of slots written with any entry contents and any unattributed value, after jnl_put/jnl_clear,
jnl_decode's readable entry set, each entry's content, and the per-tier byte sums exactly match the written state, with ncorrupt == 0.

**Validates: Requirements 2.4**
"""
from hypothesis import given, settings, strategies as st

import aimem_logic as L

# operation sequence: put(slot, entry) / clear(slot) / set unattributed
op_st = st.one_of(
    st.tuples(st.just("put"), L.slot_st, L.entry_st()),
    st.tuples(st.just("clear"), L.slot_st),
    st.tuples(st.just("ua"), L.small_bytes, L.small_bytes),
)


def _check(f, model, ua, lost):
    """compare the decode result against the reference model item by item."""
    s = L.decode(f)  # capacity 2^64-1, so no truncation is triggered
    assert s.header_ok == 1
    assert s.ncorrupt == 0
    assert s.lost_count == lost
    assert L.summary_entries(s) == {k: L.entry_key(v) for k, v in model.items()}
    # per-tier byte sums
    for t in range(L.JNL_TIERS):
        assert s.legacy[t] == sum(v.bytes for v in model.values() if v.tier == t)
        assert s.unattributed[t] == ua[t]
    # the header's total_bytes matches the readable entries (both copies)
    for c in range(2):
        h = f.copy[c].hdr
        assert h.crc == L.lib.jnl_header_crc(L.ctypes.byref(h))
        for t in range(L.JNL_TIERS):
            assert h.total_bytes[t] == s.legacy[t]
    # every valid entry in both copies has a correct crc and its valid flag set
    for slot in model:
        for c in range(2):
            e = f.copy[c].e[slot]
            assert e.valid == L.JNL_ENTRY_VALID
            assert e.crc == L.lib.jnl_entry_crc(L.ctypes.byref(e))


@settings(max_examples=300, deadline=None)
@given(state=L.state_st(), ua=st.tuples(L.small_bytes, L.small_bytes),
       lost=st.integers(0, 2**32 - 2))
def test_roundtrip_static_state(state, ua, lost):
    """Feature: aimem-restart-reclaim, Property 1: decoding is consistent after writing a static state."""
    f = L.build_file(state, ua=ua, lost_count=lost)
    _check(f, state, ua, lost)


@settings(max_examples=300, deadline=None)
@given(ops=st.lists(op_st, max_size=40))
def test_roundtrip_op_sequence(ops):
    """Feature: aimem-restart-reclaim, Property 1: after any put/clear/set-unattributed sequence, decode matches the model."""
    f = L.new_file(0)
    model, ua = {}, (0, 0)
    for op in ops:
        if op[0] == "put":
            L.put(f, op[1], op[2])
            model[op[1]] = op[2]
        elif op[0] == "clear":
            L.clear(f, op[1])
            model.pop(op[1], None)
        else:
            L.set_unattributed(f, op[1], op[2])
            ua = (op[1], op[2])
    _check(f, model, ua, 0)


@settings(max_examples=200, deadline=None)
@given(state=L.state_st(max_entries=16))
def test_roundtrip_seq_monotonic(state):
    """Feature: aimem-restart-reclaim, Property 1: seq strictly increases on each write (a later entry has a larger seq)."""
    f = L.new_file(0)
    last = 0
    for slot, e in state.items():
        L.put(f, slot, e)
        cur = f.copy[0].e[slot].seq
        assert cur > last
        assert f.copy[0].e[slot].seq == f.copy[1].e[slot].seq
        last = cur
