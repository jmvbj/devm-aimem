"""Feature: aimem-restart-reclaim, Property 9: 旧占用始终等于剩余旧条目之和
随机旧日志解码得到 legacy[2] 与条目表；随后随机序列地对旧条目执行清除（模拟 CLEAR/KILL 成功，
对应 old_entry_clear：jnl_clear 并让 legacy[tier] 减去该条目 bytes，下限 0）或保留（KEEP/WAIT/kill 失败，不变）。
每一步之后：
  1) Python 模型的 legacy[tier] 等于剩余旧条目 bytes 之和；
  2) 对日志重新 jnl_decode 得到的 legacy 与之相等（两份副本都损坏的条目不可读，不计入 legacy，
     其字节只体现在 unattributed 中，故不参与此比较）；
  3) 已清除条目的槽位（jslot_old 置 false）可被复用：jnl_put 到该槽位后再解码可读到新条目。
**Validates: Requirements 3.4, 5.4**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# 条目内 bytes 字段的字节偏移：valid4 kind4 seq8 generation8 pid4 tier4 start_time8 -> 40
BYTES_FIELD_OFF = 40

# 单步操作：清除 / 保留，下标按剩余旧条目取模
step_st = st.tuples(st.sampled_from(["clear", "keep"]), st.integers(0, 10**6))


def _corrupt_both(f, slots):
    """破坏指定槽位两份副本的 bytes 字段（crc 失配），使该条目不可读。"""
    b = L.file_bytes(f)
    for s in slots:
        for c in range(2):
            b[L.entry_offset(c, s) + BYTES_FIELD_OFF] ^= 0xFF
    return L.file_from_bytes(b)


def _model_legacy(old):
    """按剩余旧条目（slot -> entry）求各层级 bytes 之和。"""
    r = [0, 0]
    for e in old.values():
        r[e.tier] += e.bytes
    return r


@settings(max_examples=300, deadline=None)
@given(
    state=L.state_st(max_entries=20),
    corrupt_pick=st.lists(st.integers(0, 10**6), max_size=3),
    steps=st.lists(step_st, max_size=30),
    new_entry=L.entry_st(),
)
def test_legacy_equals_sum_of_remaining_old_entries(state, corrupt_pick, steps, new_entry):
    f = L.build_file(state)
    # 选择若干槽位使其两份副本都损坏（不可读条目）
    keys = sorted(state)
    bad = {keys[p % len(keys)] for p in corrupt_pick} if keys else set()
    if bad:
        f = _corrupt_both(f, bad)

    s = L.decode(f)
    assert s.ncorrupt == len(bad)
    # 旧条目表：slot -> 条目内容；jslot_old 为这些槽位的集合
    old = {s.slot[i]: s.entry[i] for i in range(s.nentries)}
    assert set(old) == set(state) - bad
    jslot_old = set(old)
    legacy = [s.legacy[0], s.legacy[1]]       # 驱动 g.legacy 的初值
    assert legacy == _model_legacy(old)

    for op, pick in steps:
        if op == "clear" and old:
            slot = sorted(old)[pick % len(old)]
            e = old.pop(slot)
            # 对应 old_entry_clear：清日志槽位、jslot_old 置 false、legacy 减去 bytes（下限 0）
            L.clear(f, slot)
            jslot_old.discard(slot)
            legacy[e.tier] = legacy[e.tier] - e.bytes if legacy[e.tier] > e.bytes else 0
        # keep：不做任何变化

        # 1) 模型 legacy 等于剩余旧条目之和
        assert legacy == _model_legacy(old)
        # 2) 重新解码的 legacy 与模型一致，剩余条目集合一致，损坏条目数不变
        d = L.decode(f)
        assert d.ncorrupt == len(bad)
        assert [d.legacy[0], d.legacy[1]] == legacy
        assert {d.slot[i] for i in range(d.nentries)} == set(old)
        assert jslot_old == set(old)

    # 3) 已清除（不再被旧代占用）的槽位可复用：put 后能解码出新条目，旧条目不受影响
    free = [sl for sl in sorted(state) if sl not in bad and sl not in jslot_old]
    if free:
        sl = free[0]
        L.put(f, sl, new_entry)
        d = L.decode(f)
        got = L.summary_entries(d)
        assert got[sl] == L.entry_key(new_entry)
        for k, e in old.items():
            assert got[k] == L.entry_key(e)
        expect = _model_legacy(old)
        expect[new_entry.tier] += new_entry.bytes
        assert [d.legacy[0], d.legacy[1]] == expect
