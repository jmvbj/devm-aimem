"""Feature: aimem-restart-reclaim, Property 1: 日志编解码往返

任意槽位集合写入任意条目内容、任意 unattributed 值，经 jnl_put/jnl_clear 后，
jnl_decode 得到的可读条目集合、每条内容、按层级字节和与写入状态完全一致，且 ncorrupt == 0。

**Validates: Requirements 2.4**
"""
from hypothesis import given, settings, strategies as st

import aimem_logic as L

# 操作序列：put(slot, entry) / clear(slot) / 设置 unattributed
op_st = st.one_of(
    st.tuples(st.just("put"), L.slot_st, L.entry_st()),
    st.tuples(st.just("clear"), L.slot_st),
    st.tuples(st.just("ua"), L.small_bytes, L.small_bytes),
)


def _check(f, model, ua, lost):
    """解码后与参考模型逐项比对。"""
    s = L.decode(f)  # 池容量取 2^64-1，不触发截断
    assert s.header_ok == 1
    assert s.ncorrupt == 0
    assert s.lost_count == lost
    assert L.summary_entries(s) == {k: L.entry_key(v) for k, v in model.items()}
    # 按层级字节和
    for t in range(L.JNL_TIERS):
        assert s.legacy[t] == sum(v.bytes for v in model.values() if v.tier == t)
        assert s.unattributed[t] == ua[t]
    # 头部汇总的 total_bytes 与可读条目一致（两份副本）
    for c in range(2):
        h = f.copy[c].hdr
        assert h.crc == L.lib.jnl_header_crc(L.ctypes.byref(h))
        for t in range(L.JNL_TIERS):
            assert h.total_bytes[t] == s.legacy[t]
    # 两份副本中每个有效条目的 crc 都正确、valid 置位
    for slot in model:
        for c in range(2):
            e = f.copy[c].e[slot]
            assert e.valid == L.JNL_ENTRY_VALID
            assert e.crc == L.lib.jnl_entry_crc(L.ctypes.byref(e))


@settings(max_examples=300, deadline=None)
@given(state=L.state_st(), ua=st.tuples(L.small_bytes, L.small_bytes),
       lost=st.integers(0, 2**32 - 2))
def test_roundtrip_static_state(state, ua, lost):
    """Feature: aimem-restart-reclaim, Property 1: 静态状态写入后解码一致。"""
    f = L.build_file(state, ua=ua, lost_count=lost)
    _check(f, state, ua, lost)


@settings(max_examples=300, deadline=None)
@given(ops=st.lists(op_st, max_size=40))
def test_roundtrip_op_sequence(ops):
    """Feature: aimem-restart-reclaim, Property 1: 任意 put/clear/设置 unattributed 序列后解码与模型一致。"""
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
    """Feature: aimem-restart-reclaim, Property 1: 每次写入后 seq 严格递增（后写的条目 seq 更大）。"""
    f = L.new_file(0)
    last = 0
    for slot, e in state.items():
        L.put(f, slot, e)
        cur = f.copy[0].e[slot].seq
        assert cur > last
        assert f.copy[0].e[slot].seq == f.copy[1].e[slot].seq
        last = cur
