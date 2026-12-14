"""Feature: aimem-restart-reclaim, Property 7: 旧占用之和不超过池容量
任意（含巨大、接近 2^64 的伪造）字节数、unattributed、损坏组合与随机池容量，
jnl_decode 后 legacy[0]+legacy[1]+unattr[0]+unattr[1] <= 池容量，且无 64 位整数回绕。
**Validates: Requirements 2.13**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# 超出 2^40 的字节数策略：混合小值、2^40 以上、接近 2^64 的伪造值
big_bytes = st.one_of(
    st.integers(0, 2**40),
    st.integers(2**40, 2**63),
    st.integers(L.U64_MAX - 2**20, L.U64_MAX),
    st.sampled_from([0, 1, 2**63, L.U64_MAX]),
)
# 池容量：随机、极小、极大
cap_st = st.one_of(
    st.integers(0, 2**40),
    st.integers(0, L.U64_MAX),
    st.sampled_from([0, 1, L.U64_MAX]),
)
ua_st = st.one_of(big_bytes, st.integers(0, L.U64_MAX))

BYTES_OFF = L.JnlEntry.bytes.offset


def _corrupt_both(f, slots):
    """翻转指定槽位两份副本的 bytes 字段首字节，使两份校验都失败。"""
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
    # Python 整数不会回绕：精确和必须不超过池容量
    assert sum(vals) <= cap, (vals, cap)
    # 与不截断结果对比：按顺序占用容量，不凭空增加、不回绕
    full = L.decode(f, L.U64_MAX)
    raw = [full.legacy[0], full.legacy[1], full.unattributed[0], full.unattributed[1]]
    remain = cap
    for got, want in zip(vals, raw):
        exp = min(want, remain)
        assert got == exp, (vals, raw, cap)
        remain -= exp
    # 池容量取 2^64-1 时，旧占用 = 可读条目层级字节和（饱和），且同样受总量上限约束
    remain = L.U64_MAX
    for t in range(L.JNL_TIERS):
        raw_t = min(sum(e.bytes for k, e in state.items() if k not in bad and e.tier == t), L.U64_MAX)
        exp = min(raw_t, remain)
        assert full.legacy[t] == exp, (t, full.legacy[t], exp)
        remain -= exp
    assert s.ncorrupt == len(bad)
