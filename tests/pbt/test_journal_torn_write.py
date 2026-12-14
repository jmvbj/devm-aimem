"""Feature: aimem-restart-reclaim, Property 3: 写入中断不产生混合条目
对 jnl_put 的写入顺序（每份副本：valid=0 → 内容与 crc 按字节写入 → valid=VALID；A、B 依次；
随后 A、B 头部依次重写）在任意中断点截断，解码得到的目标槽位条目必须等于旧条目或新条目，
不得出现混合内容；旧条目不存在时只能是“不存在”或新条目。
中断通过对字节快照打补丁来模拟，不修改 src/ 与 aimem_logic.py。
**Validates: Requirements 2.4**
"""
import ctypes
import struct
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# 条目内容区（kind..crc）在条目内的字节范围；valid 为条目首个 4 字节字，按单次 32 位写入视为原子
CONTENT_OFF = 4
CONTENT_LEN = L.SIZEOF_ENTRY - CONTENT_OFF
VALID_BYTES = struct.pack("<I", L.JNL_ENTRY_VALID)
ZERO4 = b"\x00\x00\x00\x00"

# 中断点阶段编号
# 0/3: 副本 A/B valid=0 已写；1/4: 副本内容前缀 k 字节已写（valid 仍为 0）；2/5: valid=VALID 已写
# 6/7: 头部 A/B 前缀 k 字节已写
def _stage_k_max(stage):
    if stage in (1, 4):
        return CONTENT_LEN
    if stage in (6, 7):
        return L.SIZEOF_HEADER
    return 0

def _patch_entry(cur, nb, copy, slot, stage_in_copy, k):
    """按单份副本的写入阶段对 cur 打补丁。"""
    base = L.entry_offset(copy, slot)
    if stage_in_copy == 0:
        cur[base:base + 4] = ZERO4
    elif stage_in_copy == 1:
        cur[base:base + 4] = ZERO4
        cur[base + CONTENT_OFF:base + CONTENT_OFF + k] = nb[base + CONTENT_OFF:base + CONTENT_OFF + k]
    else:
        cur[base:base + L.SIZEOF_ENTRY] = nb[base:base + L.SIZEOF_ENTRY]

def _patch_header(cur, nb, copy, k):
    h = L.header_offset(copy)
    cur[h:h + k] = nb[h:h + k]

def state_at(ob, nb, slot, stage, k):
    """返回在 (stage, k) 处中断时的文件字节：此前阶段全部完成，当前阶段只完成 k 字节。"""
    cur = bytearray(ob)
    # 副本 A 条目
    if stage <= 2:
        _patch_entry(cur, nb, 0, slot, stage, k)
        return cur
    _patch_entry(cur, nb, 0, slot, 2, 0)
    # 副本 B 条目
    if stage <= 5:
        _patch_entry(cur, nb, 1, slot, stage - 3, k)
        return cur
    _patch_entry(cur, nb, 1, slot, 2, 0)
    # 头部
    if stage == 6:
        _patch_header(cur, nb, 0, k)
        return cur
    _patch_header(cur, nb, 0, L.SIZEOF_HEADER)
    _patch_header(cur, nb, 1, k)
    return cur

def _setup(others, slot, old, new):
    """构造旧文件字节（目标槽位可无旧条目）与写入新条目后的字节。"""
    f = L.build_file({s: e for s, e in others.items() if s != slot})
    if old is not None:
        L.put(f, slot, old)
    ob = L.file_bytes(f)
    g = L.clone_file(f)
    L.put(g, slot, new)
    return ob, L.file_bytes(g)

def _check(ob, nb, others, slot, old, new, stage, k):
    cur = state_at(ob, nb, slot, stage, k)
    s = L.decode(L.file_from_bytes(cur))
    got = L.summary_entries(s)
    allowed = {L.entry_key(new)}
    if old is not None:
        allowed.add(L.entry_key(old))
    # 目标槽位：旧条目存在时必须是旧或新；旧条目不存在时可以不存在（半写槽位被丢弃）或为新
    if slot in got:
        assert got[slot] in allowed, f"混合条目: stage={stage} k={k} got={got[slot]}"
    else:
        assert old is None, f"旧条目丢失: stage={stage} k={k}"
    # 其他槽位不受影响
    for s2, e2 in others.items():
        if s2 != slot:
            assert got.get(s2) == L.entry_key(e2), f"其他槽位被破坏: slot={s2}"
    # 头部必须仍可用（A、B 不会同时损坏）
    assert s.header_ok == 1

stage_st = st.integers(0, 7)

@st.composite
def point_st(draw):
    stage = draw(stage_st)
    kmax = _stage_k_max(stage)
    # 偏向边界：0、满长与随机字节位置
    k = draw(st.one_of(st.integers(0, kmax), st.sampled_from([0, 1, kmax - 1, kmax]) if kmax else st.just(0)))
    return stage, max(0, min(k, kmax))

@settings(max_examples=300, deadline=None)
@given(
    slot=L.slot_st,
    old=st.one_of(st.none(), L.entry_st()),
    new=L.entry_st(),
    others=L.state_st(max_entries=6),
    point=point_st(),
)
def test_torn_write_never_mixes(slot, old, new, others, point):
    ob, nb = _setup(others, slot, old, new)
    _check(ob, nb, others, slot, old, new, *point)

@settings(max_examples=200, deadline=None)
@given(slot=L.slot_st, old=st.one_of(st.none(), L.entry_st()), new=L.entry_st())
def test_torn_write_every_step(slot, old, new):
    """对同一对 (旧, 新) 遍历副本 A、B 的所有写入步骤（含每个字节前缀）。"""
    ob, nb = _setup({}, slot, old, new)
    for stage in range(8):
        step = 1 if stage in (0, 2, 3, 5) else 7  # 内容/头部区间按 7 字节步长 + 末尾，控制耗时
        kmax = _stage_k_max(stage)
        ks = sorted(set(list(range(0, kmax + 1, step)) + [kmax]))
        for k in ks:
            _check(ob, nb, {}, slot, old, new, stage, k)

def test_exhaustive_every_byte_fixed_example():
    """固定样例：逐字节遍历全部中断点（旧条目存在）。"""
    old = L.make_entry(kind=0, generation=1, pid=11, tier=0, start_time=5, bytes_=100, objs=[(1, 2), (3, 4)])
    new = L.make_entry(kind=1, generation=2, pid=22, tier=1, start_time=9, bytes_=200, objs=[(7, 8)])
    ob, nb = _setup({}, 5, old, new)
    for stage in range(8):
        for k in range(_stage_k_max(stage) + 1):
            _check(ob, nb, {}, 5, old, new, stage, k)
