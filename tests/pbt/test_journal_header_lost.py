"""Feature: aimem-restart-reclaim, Property 6: both headers corrupt yields zero old usage and accumulates the loss count
When both headers are corrupt (various methods): header_ok=0, no readable entries, legacy and unattributed both 0,
lost_count +1 (saturating at UINT32_MAX); after rebuilding with jnl_init(f, lost_count), repeated corrupt-decode rounds
accumulate the loss count correctly.
**Validates: Requirements 2.11**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

U32_MAX = 0xFFFFFFFF
HDR = L.SIZEOF_HEADER

# lost_count: ordinary values and near-saturation boundary values
lost_st = st.one_of(
    st.integers(0, 1000),
    st.integers(0, U32_MAX),
    st.integers(U32_MAX - 3, U32_MAX),
)

# ways to corrupt one header: flip a bit, zero it all, fill with 0xFF, random garbage, overwrite a single byte
corrupt_st = st.one_of(
    st.tuples(st.just("flip"), st.integers(0, HDR - 1), st.integers(0, 7)),
    st.tuples(st.just("zero")),
    st.tuples(st.just("ff")),
    st.tuples(st.just("garbage"), st.binary(min_size=HDR, max_size=HDR)),
    st.tuples(st.just("byte"), st.integers(0, HDR - 1), st.integers(1, 255)),
)


def _apply(buf, copy, how):
    """corrupt copy number `copy`s header by the given method (modifying the bytearray in place)."""
    off = L.header_offset(copy)
    kind = how[0]
    if kind == "flip":
        buf[off + how[1]] ^= 1 << how[2]
    elif kind == "zero":
        buf[off:off + HDR] = bytes(HDR)
    elif kind == "ff":
        buf[off:off + HDR] = b"\xff" * HDR
    elif kind == "garbage":
        buf[off:off + HDR] = how[1]
    elif kind == "byte":
        buf[off + how[1]] ^= how[2]  # XOR a non-zero value, so it definitely changes


def _corrupt_both(f, h0, h1):
    """corrupt both headers and return the new journal; if it happens not to change anything (e.g. zeroing an already-zero area) force one bit flip."""
    b = L.file_bytes(f)
    orig = bytes(b)
    _apply(b, 0, h0)
    _apply(b, 1, h1)
    for c in range(2):
        o = L.header_offset(c)
        if b[o:o + HDR] == orig[o:o + HDR]:
            b[o] ^= 1
    return L.file_from_bytes(b)


def _check_lost(f, expect_lost):
    s = L.decode(f)
    assert s.header_ok == 0
    assert s.nentries == 0
    assert L.summary_entries(s) == {}
    for t in range(L.JNL_TIERS):
        assert s.legacy[t] == 0
        assert s.unattributed[t] == 0
    assert s.lost_count == expect_lost
    return s


def _sat_inc(n):
    return n if n == U32_MAX else n + 1


@settings(max_examples=300, deadline=None)
@given(state=L.state_st(max_entries=16),
       ua=st.tuples(L.small_bytes, L.small_bytes),
       lost=lost_st, h0=corrupt_st, h1=corrupt_st)
def test_both_headers_bad_zero_legacy(state, ua, lost, h0, h1):
    """Feature: aimem-restart-reclaim, Property 6: after one corruption, old usage is zero and lost_count saturating-+1."""
    f = L.build_file(state, ua, lost)
    # first confirm decoding works before corruption
    assert L.decode(f).header_ok == 1
    g = _corrupt_both(f, h0, h1)
    _check_lost(g, _sat_inc(lost))


@settings(max_examples=200, deadline=None)
@given(lost=lost_st, rounds=st.lists(
    st.tuples(L.state_st(max_entries=8), st.tuples(L.small_bytes, L.small_bytes),
              corrupt_st, corrupt_st),
    min_size=1, max_size=6))
def test_lost_count_accumulates(lost, rounds):
    """Feature: aimem-restart-reclaim, Property 6: after a jnl_init rebuild, repeated corrupt-decode rounds accumulate the loss count correctly."""
    f = L.new_file(lost)
    expect = lost
    for state, ua, h0, h1 in rounds:
        # write a new state into the rebuilt journal, then corrupt both headers
        for slot, e in state.items():
            L.put(f, slot, e)
        if ua != (0, 0):
            L.set_unattributed(f, *ua)
        g = _corrupt_both(f, h0, h1)
        expect = _sat_inc(expect)
        s = _check_lost(g, expect)
        # rebuild with the decoded loss count (the driver restart flow)
        f = L.new_file(s.lost_count)
        s2 = L.decode(f)
        assert s2.header_ok == 1 and s2.nentries == 0
        assert s2.lost_count == expect
    assert L.decode(f).lost_count == expect


def test_both_headers_bad_saturates():
    """lost_count stays unchanged when it is already UINT32_MAX."""
    f = L.new_file(U32_MAX)
    g = _corrupt_both(f, ("zero",), ("ff",))
    _check_lost(g, U32_MAX)