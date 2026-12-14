"""回归测试：jnl_refresh_header 累加条目字节数必须饱和，不得回绕。
缺陷：同层多个伪造巨大字节数（如 2^63+5 与 2^63+7）相加回绕为 12，
头部 total_bytes 被低估，破坏其中一个条目后 unattributed 随之被低估。
**Validates: Requirements 2.13**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

BYTES_OFF = L.JnlEntry.bytes.offset
MASK = L.U64_MAX

# 巨大值为主：大量接近或超过 2^63 的字节数，使同层累加容易越界
huge_bytes = st.one_of(
    st.integers(2**62, MASK),
    st.integers(MASK - 2**20, MASK),
    st.sampled_from([2**63, 2**63 + 5, 2**63 + 7, MASK]),
    st.integers(0, 2**40),
)


def _corrupt_both(f, slots):
    """翻转指定槽位两份副本 bytes 字段首字节，使两份校验都失败。"""
    b = L.file_bytes(f)
    for slot in slots:
        for c in (0, 1):
            b[L.entry_offset(c, slot) + BYTES_OFF] ^= 0xFF
    return L.file_from_bytes(b)


def _sat(vals):
    return min(sum(vals), MASK)


def test_counterexample_two_entries_wrap():
    """固定反例：同层 2^63+5 与 2^63+7，破坏后者，total_bytes 不得回绕为 12。"""
    state = {
        0: L.make_entry(tier=0, bytes_=2**63 + 5),
        1: L.make_entry(tier=0, bytes_=2**63 + 7),
    }
    f = L.build_file(state)
    # 头部 total_bytes 必须饱和为 2^64-1，而不是回绕为 12
    assert f.copy[0].hdr.total_bytes[0] == MASK
    assert f.copy[1].hdr.total_bytes[0] == MASK
    g = _corrupt_both(f, {1})
    s = L.decode(g, MASK)
    assert s.ncorrupt == 1
    assert s.legacy[0] == 2**63 + 5
    # unattributed = 饱和总量 - 可读字节数，且不为 0（修复前被低估为 0）
    assert s.unattributed[0] == MASK - (2**63 + 5)


@st.composite
def scenario_st(draw):
    state = draw(L.state_st(max_entries=24, bytes_st=huge_bytes))
    bad = set()
    if state:
        bad = draw(st.sets(st.sampled_from(sorted(state)), max_size=len(state)))
    return state, bad


@settings(max_examples=300, deadline=None)
@given(scenario_st())
def test_total_bytes_saturates_and_unattributed_not_underestimated(sc):
    state, bad = sc
    f = L.build_file(state)
    # 头部 total_bytes 等于各层有效条目字节的饱和和（两份副本一致）
    for t in range(L.JNL_TIERS):
        want = _sat([e.bytes for e in state.values() if e.tier == t])
        for c in (0, 1):
            if state:
                assert f.copy[c].hdr.total_bytes[t] == want, (t, c)
    g = _corrupt_both(f, bad)
    s = L.decode(g, MASK)
    assert s.ncorrupt == len(bad)
    # 期望：legacy 为可读条目饱和和；ua = 饱和总量 - legacy（仅当有损坏条目）
    legacy, ua = [], []
    for t in range(L.JNL_TIERS):
        tot = _sat([e.bytes for e in state.values() if e.tier == t])
        lg = _sat([e.bytes for k, e in state.items() if k not in bad and e.tier == t])
        legacy.append(lg)
        ua.append(_sat([0, tot - lg]) if bad and tot > lg else 0)
    # 容量取 2^64-1 时按 legacy0、legacy1、ua0、ua1 的顺序截断
    remain = MASK
    got = [s.legacy[0], s.legacy[1], s.unattributed[0], s.unattributed[1]]
    for g_, w_ in zip(got, legacy + ua):
        exp = min(w_, remain)
        assert g_ == exp, (got, legacy, ua)
        remain -= exp
