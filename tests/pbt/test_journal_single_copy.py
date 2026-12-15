"""Feature: aimem-restart-reclaim, Property 4: corrupting one copy does not affect the result
For any valid journal state, corrupt only one copy (entry: flip a byte / zero / change crc / overwrite valid; header: the same methods),
with the other copy intact; jnl_decode's result (entries, legacy, unattributed, ncorrupt=0, header_ok)
is identical to the uncorrupted result.
**Validates: Requirements 2.5**

Note: corrupt only "slots with a valid entry". Corrupting one copy of an empty slot leaves one all-zero and one non-zero copy,
which jnl_decode counts as ncorrupt (that falls under requirement 2.6, not this property).
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# corruption methods
MODES = ["flip", "zero_all", "bad_crc", "bad_valid", "zero_valid"]
mode_st = st.sampled_from(MODES)


def _damage(buf, base, size, crc_off, valid_off, mode, off, xor, rnd):
    """corrupt within buf[base:base+size] by `mode`; ensure the region actually changes."""
    before = bytes(buf[base:base + size])
    if mode == "flip":
        buf[base + off % size] ^= xor            # xor in 1..255, so it definitely changes
    elif mode == "zero_all":
        buf[base:base + size] = bytes(size)
    elif mode == "bad_crc":
        buf[base + crc_off:base + crc_off + 8] = (
            (int.from_bytes(before[crc_off:crc_off + 8], "little") ^ rnd) & L.U64_MAX
        ).to_bytes(8, "little")
    elif mode == "bad_valid":
        v = int.from_bytes(before[valid_off:valid_off + 4], "little") ^ (rnd & 0xFFFFFFFF)
        buf[base + valid_off:base + valid_off + 4] = v.to_bytes(4, "little")
    elif mode == "zero_valid":
        buf[base + valid_off:base + valid_off + 4] = bytes(4)
    return bytes(buf[base:base + size]) != before


def _same(s0, s1):
    assert s1.header_ok == s0.header_ok == 1
    assert s1.ncorrupt == 0
    assert s1.lost_count == s0.lost_count
    assert L.summary_entries(s1) == L.summary_entries(s0)
    for t in range(L.JNL_TIERS):
        assert s1.legacy[t] == s0.legacy[t]
        assert s1.unattributed[t] == s0.unattributed[t]


_nonzero = st.integers(1, 255)
_rnd = st.integers(1, L.U64_MAX)
_ENTRY_CRC_OFF = L.SIZEOF_ENTRY - 8
_HDR_CRC_OFF = L.SIZEOF_HEADER - 8


@settings(max_examples=300, deadline=None)
@given(
    state=L.state_st(max_entries=24),
    ua=st.tuples(L.small_bytes, L.small_bytes),
    plan=st.lists(
        st.tuples(st.integers(0, 1), mode_st, st.integers(0, L.SIZEOF_ENTRY - 1), _nonzero, _rnd),
        min_size=24, max_size=24),
    data=st.data(),
)
def test_entry_single_copy_damage(state, ua, plan, data):
    """each entry corrupts only A or B (a mix is allowed, but never both copies of one slot); the result is unchanged."""
    f = L.build_file(state, ua)
    ref = L.decode(f)
    buf = L.file_bytes(f)
    for (slot, _), (copy, mode, off, xor, rnd) in zip(sorted(state.items()), plan):
        _damage(buf, L.entry_offset(copy, slot), L.SIZEOF_ENTRY,
                _ENTRY_CRC_OFF, 0, mode, off, xor, rnd)
    _same(ref, L.decode(L.file_from_bytes(buf)))


@settings(max_examples=300, deadline=None)
@given(
    state=L.state_st(max_entries=24),
    ua=st.tuples(L.small_bytes, L.small_bytes),
    copy=st.integers(0, 1),
    mode=mode_st,
    off=st.integers(0, L.SIZEOF_HEADER - 1),
    xor=_nonzero,
    rnd=_rnd,
)
def test_header_single_copy_damage(state, ua, copy, mode, off, xor, rnd):
    """corrupt only one header, with the other header and all entries intact; the result is unchanged."""
    f = L.build_file(state, ua)
    ref = L.decode(f)
    buf = L.file_bytes(f)
    # the header's 'valid' is the first field magic (offset 0), used by bad_valid/zero_valid to corrupt the magic
    _damage(buf, L.header_offset(copy), L.SIZEOF_HEADER, _HDR_CRC_OFF, 0, mode, off, xor, rnd)
    _same(ref, L.decode(L.file_from_bytes(buf)))


@settings(max_examples=300, deadline=None)
@given(
    state=L.state_st(max_entries=24),
    ua=st.tuples(L.small_bytes, L.small_bytes),
    copy=st.integers(0, 1),
    mode=mode_st,
    seed=st.randoms(use_true_random=False),
)
def test_whole_copy_damage(state, ua, copy, mode, seed):
    """corrupt one copys header and all its entry-bearing slots together, with the other copy intact; the result is unchanged."""
    f = L.build_file(state, ua)
    ref = L.decode(f)
    buf = L.file_bytes(f)
    _damage(buf, L.header_offset(copy), L.SIZEOF_HEADER, _HDR_CRC_OFF, 0, mode,
            seed.randrange(L.SIZEOF_HEADER), seed.randrange(1, 256), seed.randrange(1, L.U64_MAX))
    for slot in state:
        _damage(buf, L.entry_offset(copy, slot), L.SIZEOF_ENTRY, _ENTRY_CRC_OFF, 0, mode,
                seed.randrange(L.SIZEOF_ENTRY), seed.randrange(1, 256), seed.randrange(1, L.U64_MAX))
    _same(ref, L.decode(L.file_from_bytes(buf)))