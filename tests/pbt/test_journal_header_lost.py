"""Feature: aimem-restart-reclaim, Property 6: 两份头部都坏时零旧占用并累计丢失次数
两份头部都损坏（多种破坏方式）时：header_ok=0、可读条目为空、legacy 与 unattributed 均为 0、
lost_count 加 1（在 UINT32_MAX 处饱和）；用 jnl_init(f, lost_count) 重建后连续多轮破坏-解码，
丢失计数累计正确。
**Validates: Requirements 2.11**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

U32_MAX = 0xFFFFFFFF
HDR = L.SIZEOF_HEADER

# lost_count：常规值与接近饱和的边界值
lost_st = st.one_of(
    st.integers(0, 1000),
    st.integers(0, U32_MAX),
    st.integers(U32_MAX - 3, U32_MAX),
)

# 单份头部的破坏方式：翻转比特、整体清零、整体填充 0xFF、随机垃圾、改写单字节
corrupt_st = st.one_of(
    st.tuples(st.just("flip"), st.integers(0, HDR - 1), st.integers(0, 7)),
    st.tuples(st.just("zero")),
    st.tuples(st.just("ff")),
    st.tuples(st.just("garbage"), st.binary(min_size=HDR, max_size=HDR)),
    st.tuples(st.just("byte"), st.integers(0, HDR - 1), st.integers(1, 255)),
)


def _apply(buf, copy, how):
    """按指定方式破坏第 copy 份副本的头部（原地修改 bytearray）。"""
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
        buf[off + how[1]] ^= how[2]  # 异或非零值，保证一定改变


def _corrupt_both(f, h0, h1):
    """破坏两份头部并返回新日志；若恰好未改变内容（如清零已是全零）则强制翻转一位。"""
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
    """Feature: aimem-restart-reclaim, Property 6: 一次破坏后旧占用为零且 lost_count 饱和加 1。"""
    f = L.build_file(state, ua, lost)
    # 先确认破坏前解码正常
    assert L.decode(f).header_ok == 1
    g = _corrupt_both(f, h0, h1)
    _check_lost(g, _sat_inc(lost))


@settings(max_examples=200, deadline=None)
@given(lost=lost_st, rounds=st.lists(
    st.tuples(L.state_st(max_entries=8), st.tuples(L.small_bytes, L.small_bytes),
              corrupt_st, corrupt_st),
    min_size=1, max_size=6))
def test_lost_count_accumulates(lost, rounds):
    """Feature: aimem-restart-reclaim, Property 6: jnl_init 重建后多轮破坏-解码，丢失计数累计正确。"""
    f = L.new_file(lost)
    expect = lost
    for state, ua, h0, h1 in rounds:
        # 在重建后的日志里写入新状态，再破坏两份头部
        for slot, e in state.items():
            L.put(f, slot, e)
        if ua != (0, 0):
            L.set_unattributed(f, *ua)
        g = _corrupt_both(f, h0, h1)
        expect = _sat_inc(expect)
        s = _check_lost(g, expect)
        # 用解码得到的丢失计数重建（驱动重启流程）
        f = L.new_file(s.lost_count)
        s2 = L.decode(f)
        assert s2.header_ok == 1 and s2.nentries == 0
        assert s2.lost_count == expect
    assert L.decode(f).lost_count == expect


def test_both_headers_bad_saturates():
    """lost_count 已为 UINT32_MAX 时保持不变。"""
    f = L.new_file(U32_MAX)
    g = _corrupt_both(f, ("zero",), ("ff",))
    _check_lost(g, U32_MAX)