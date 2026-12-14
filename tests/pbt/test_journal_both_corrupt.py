"""Feature: aimem-restart-reclaim, Property 5: 两份都坏的条目只进入来源不明旧占用
随机状态写入后，让随机子集条目的 A、B 两份都损坏（内容保证非全零，避免被当作空槽），
jnl_decode 之后：
  - 这些条目不出现在输出条目中（不会成为可结束的持有者）；
  - ncorrupt 等于损坏个数；
  - unattributed[t] = 头部原有 unattributed[t] + 被破坏条目在层级 t 的字节之和
    （即头部 total_bytes 减可读和），再按池容量截断。
**Validates: Requirements 2.6, 2.7**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# 被 crc 覆盖、且破坏后条目必然非全零的字段（偏移取自 ctypes 结构体定义）
_FIELDS = ["valid", "kind", "seq", "generation", "pid", "tier",
           "start_time", "bytes", "nobj", "blockmap", "crc"]


def _field_span(name):
    d = getattr(L.JnlEntry, name)
    return d.offset, d.size


@st.composite
def case_st(draw):
    """生成 (状态, 初始 unattributed, 损坏计划：槽位 -> 两份副本各自的(字段, 比特号))。"""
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
    """翻转指定字段中的一个比特（比特号对字段宽度取模），原地修改 f。"""
    off, size = _field_span(field)
    b = bit % (size * 8)
    raw = L.file_bytes(f)
    raw[L.entry_offset(copy, slot) + off + b // 8] ^= 1 << (b % 8)
    g = L.file_from_bytes(raw)
    L.ctypes.memmove(L.ctypes.byref(f), L.ctypes.byref(g), L.SIZEOF_FILE)


def _expected(state, ua, bad, cap):
    """参考模型：按 legacy[0]、legacy[1]、unattr[0]、unattr[1] 顺序按池容量截断。"""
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
            # 保证内容非全零（否则会被视为空槽，不属于本性质范围）
            assert any(raw[o:o + L.SIZEOF_ENTRY])
    return f


@settings(max_examples=300, deadline=None)
@given(case=case_st())
def test_both_corrupt_to_unattributed(case):
    """Property 5：池容量充足时，损坏条目不输出，ncorrupt 与 unattributed 精确相符。"""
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
    """Property 5：考虑池容量截断时，unattributed 仍与参考模型一致，且总和不超过池容量。"""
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
