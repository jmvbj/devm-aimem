"""Feature: aimem-restart-reclaim, Property 4: 单份副本损坏不影响结果
对任意合法日志状态，只破坏其中一份副本（条目：翻转字节/清零/改 crc/覆盖 valid；头部：同样手段），
另一份保持完好时，jnl_decode 的结果（条目、legacy、unattributed、ncorrupt=0、header_ok）
与未破坏时完全相同。
**Validates: Requirements 2.5**

说明：只破坏"有有效条目的槽位"。若破坏空槽的一份副本，则该槽一份全零、一份非零，
按 jnl_decode 的语义会计为 ncorrupt（属于需求 2.6 的范畴，不在本性质内）。
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# 破坏手段
MODES = ["flip", "zero_all", "bad_crc", "bad_valid", "zero_valid"]
mode_st = st.sampled_from(MODES)


def _damage(buf, base, size, crc_off, valid_off, mode, off, xor, rnd):
    """在 buf[base:base+size] 区域内按 mode 破坏；保证区域内容确实发生变化。"""
    before = bytes(buf[base:base + size])
    if mode == "flip":
        buf[base + off % size] ^= xor            # xor 取 1..255，必然改变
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
    """每个条目各自只破坏 A 或 B 之一（可混合，但同一槽位绝不两份都坏），结果不变。"""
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
    """只破坏一份头部，另一份头部与全部条目完好，结果不变。"""
    f = L.build_file(state, ua)
    ref = L.decode(f)
    buf = L.file_bytes(f)
    # 头部 valid 对应首字段 magic（偏移 0），用于 bad_valid/zero_valid 破坏魔数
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
    """同一份副本的头部与全部有条目槽位同时被破坏，另一份完好，结果不变。"""
    f = L.build_file(state, ua)
    ref = L.decode(f)
    buf = L.file_bytes(f)
    _damage(buf, L.header_offset(copy), L.SIZEOF_HEADER, _HDR_CRC_OFF, 0, mode,
            seed.randrange(L.SIZEOF_HEADER), seed.randrange(1, 256), seed.randrange(1, L.U64_MAX))
    for slot in state:
        _damage(buf, L.entry_offset(copy, slot), L.SIZEOF_ENTRY, _ENTRY_CRC_OFF, 0, mode,
                seed.randrange(L.SIZEOF_ENTRY), seed.randrange(1, 256), seed.randrange(1, L.U64_MAX))
    _same(ref, L.decode(L.file_from_bytes(buf)))