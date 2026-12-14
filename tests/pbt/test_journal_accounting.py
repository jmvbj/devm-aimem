"""Feature: aimem-restart-reclaim, Property 2: 日志与账目一致
按 devm_aimem.c 的真实写入语义建模：
  - jslot_alloc / jslot_release：槽位按"当前代未占用且旧代未占用"的最低下标分配，
    arena 用 [0,128)，权重用 [128,192)；
  - grant：先占 arena 槽位（无空槽 -> EAGAIN，状态不变），逐块创建，失败则 arena_trim 回滚到
    first_block；成功后 arena_jnl_sync；
  - arena_trim：块数变化（n>0）或块数为 0 时才 arena_jnl_sync；
  - arena_jnl_sync：jslot<0 直接返回；块数为 0 释放（jnl_clear）；否则 jnl_put(bytes=块数*block_bytes, obj=块列表)；
  - wslot_acquire / wslot_release：按 (pid,start_time) 引用计数，首次 jnl_put(bytes=0, obj=[vault])，
    最后一个引用释放时才 jnl_clear；
  - 关闭连接：arena_destroy（trim 到 0）+ wslot_release。
参考账目模型只记录每个持有者的块数/字节/层级，与真实 jnl_put/jnl_clear 并行执行。
任意时刻 jnl_decode 的各层级 legacy 之和 == 参考模型各持有者字节之和，两份头部 total_bytes 一致；
序列末尾全部释放（含清除旧代条目）后为 0。
**Validates: Requirements 1.2, 1.3, 1.5, 1.6, 1.7**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

GEN_NOW = 7777        # 当前代驱动启动时间
GEN_OLD = 1111        # 旧代
VAULT = (0xABCD, 0x1234)   # 权重库对象 dev/ino
NCONN = 5
PIDS = (101, 102, 103)    # 少量 pid，使多个连接共享同一进程的权重槽位


def _start(pid):
    """start_time 由 pid 唯一确定（模拟内核报告值）。"""
    return pid * 1000 + 5


class Model:
    """驱动状态的参考模型，同时驱动真实日志。"""

    def __init__(self, f, block_bytes, conns, old_arena, old_weights, old_entries):
        self.f = f
        self.B = block_bytes
        self.conns = conns            # [(pid, tier)]
        self.used = set()             # jslot_used
        self.old = set(old_arena) | set(old_weights)   # jslot_old
        self.old_entries = old_entries  # {slot: entry}，旧代条目（直到被清除）
        self.arena = [dict(slot=-1, objs=[]) for _ in conns]
        self.wslot = [-1] * len(conns)
        self.wproc = {}               # (pid,start) -> dict(slot, refs, tier)
        self.next_obj = 1

    # ---- 槽位
    def alloc(self, kind):
        lo, hi = (0, L.JNL_ARENA_SLOTS) if kind == L.JNL_KIND_ARENA else (L.JNL_ARENA_SLOTS, L.JNL_SLOTS)
        for i in range(lo, hi):
            if i not in self.used and i not in self.old:
                self.used.add(i)
                return i
        return -1

    def release(self, slot):
        L.clear(self.f, slot)
        self.used.discard(slot)

    # ---- arena
    def sync(self, c):
        a = self.arena[c]
        if a["slot"] < 0:
            return
        if not a["objs"]:
            self.release(a["slot"])
            a["slot"] = -1
            return
        pid, tier = self.conns[c]
        L.put(self.f, a["slot"], L.make_entry(
            kind=L.JNL_KIND_ARENA, generation=GEN_NOW, pid=pid, tier=tier,
            start_time=_start(pid), bytes_=len(a["objs"]) * self.B, objs=list(a["objs"])))

    def trim(self, c, keep):
        a = self.arena[c]
        n = 0
        while len(a["objs"]) > keep:
            a["objs"].pop()
            n += 1
        if n or not a["objs"]:
            self.sync(c)

    def grant(self, c, add, fail_after):
        a = self.arena[c]
        if a["slot"] < 0:
            a["slot"] = self.alloc(L.JNL_KIND_ARENA)
            if a["slot"] < 0:
                return           # EAGAIN，状态不变
        first = len(a["objs"])
        for k in range(add):
            if fail_after is not None and k == fail_after:
                self.trim(c, first)   # 失败回滚
                return
            a["objs"].append((0x100, self.next_obj))
            self.next_obj += 1
        self.sync(c)

    # ---- 权重
    def weights(self, c):
        if self.wslot[c] >= 0:
            return
        pid, tier = self.conns[c]
        key = (pid, _start(pid))
        w = self.wproc.get(key)
        if w and w["refs"]:
            w["refs"] += 1
            self.wslot[c] = w["slot"]
            return
        s = self.alloc(L.JNL_KIND_WEIGHTS)
        if s < 0:
            return               # EAGAIN
        self.wproc[key] = dict(slot=s, refs=1, tier=tier)
        L.put(self.f, s, L.make_entry(
            kind=L.JNL_KIND_WEIGHTS, generation=GEN_NOW, pid=pid, tier=tier,
            start_time=_start(pid), bytes_=0, objs=[VAULT]))
        self.wslot[c] = s

    def wrelease(self, c):
        s = self.wslot[c]
        self.wslot[c] = -1
        if s < L.JNL_ARENA_SLOTS:
            return
        for key, w in list(self.wproc.items()):
            if w["slot"] == s and w["refs"] > 0:
                w["refs"] -= 1
                if w["refs"] == 0:
                    del self.wproc[key]
                    self.release(s)
                return

    def close(self, c):
        self.trim(c, 0)
        self.wrelease(c)

    # ---- 参考账目
    def holder_bytes(self):
        """每个持有者（arena 连接、旧代条目）的字节，按层级汇总；权重条目字节为 0。"""
        tot = [0, 0]
        for c, a in enumerate(self.arena):
            tot[self.conns[c][1]] += len(a["objs"]) * self.B
        for e in self.old_entries.values():
            tot[e.tier] += e.bytes
        return tot

    def expected_entries(self):
        exp = {}
        for c, a in enumerate(self.arena):
            if a["slot"] >= 0:
                pid, tier = self.conns[c]
                exp[a["slot"]] = L.entry_key(L.make_entry(
                    kind=L.JNL_KIND_ARENA, generation=GEN_NOW, pid=pid, tier=tier,
                    start_time=_start(pid), bytes_=len(a["objs"]) * self.B, objs=a["objs"]))
        for (pid, st_), w in self.wproc.items():
            exp[w["slot"]] = L.entry_key(L.make_entry(
                kind=L.JNL_KIND_WEIGHTS, generation=GEN_NOW, pid=pid, tier=w["tier"],
                start_time=st_, bytes_=0, objs=[VAULT]))
        for slot, e in self.old_entries.items():
            exp[slot] = L.entry_key(e)
        return exp

    def check(self):
        s = L.decode(self.f)
        assert s.header_ok == 1
        assert s.ncorrupt == 0
        assert s.unattributed[0] == 0 and s.unattributed[1] == 0
        # 条目逐项一致（槽位、内容、对象列表）
        assert L.summary_entries(s) == self.expected_entries()
        # 槽位互不冲突（当前代与旧代）
        assert not (self.used & self.old)
        # 各层级 legacy 之和等于参考模型各持有者字节之和
        ref = self.holder_bytes()
        assert [s.legacy[0], s.legacy[1]] == ref
        # 两份头部 total_bytes 一致且等于参考值，crc 有效
        for c in range(2):
            h = self.f.copy[c].hdr
            assert h.crc == L.lib.jnl_header_crc(L.ctypes.byref(h))
            assert [h.total_bytes[0], h.total_bytes[1]] == ref


# ---------------------------------------------------------------- 生成策略
arena_slot_st = st.integers(0, L.JNL_ARENA_SLOTS - 1)
weight_slot_st = st.integers(L.JNL_ARENA_SLOTS, L.JNL_SLOTS - 1)


def _slots_st(slot_st, rng):
    """旧代占用槽位：稀疏或几乎占满（用于触发无空槽 EAGAIN）。"""
    return st.one_of(
        st.sets(slot_st, max_size=6),
        st.builds(lambda free: set(rng) - free, st.sets(slot_st, max_size=2)),
    )


op_st = st.one_of(
    st.tuples(st.just("grant"), st.integers(0, NCONN - 1), st.integers(0, 4),
              st.one_of(st.none(), st.integers(0, 4))),
    st.tuples(st.just("trim"), st.integers(0, NCONN - 1), st.integers(0, 6)),
    st.tuples(st.just("weights"), st.integers(0, NCONN - 1)),
    st.tuples(st.just("close"), st.integers(0, NCONN - 1)),
)


@st.composite
def scenario_st(draw):
    conns = draw(st.lists(st.tuples(st.sampled_from(PIDS), st.integers(0, 1)),
                          min_size=NCONN, max_size=NCONN))
    block_bytes = draw(st.sampled_from([4096, 1 << 20, 3 << 20, 1 << 30]))
    old_a = draw(_slots_st(arena_slot_st, range(0, L.JNL_ARENA_SLOTS)))
    old_w = draw(_slots_st(weight_slot_st, range(L.JNL_ARENA_SLOTS, L.JNL_SLOTS)))
    old_entries = {}
    for slot in sorted(old_a | old_w):
        kind = L.JNL_KIND_ARENA if slot < L.JNL_ARENA_SLOTS else L.JNL_KIND_WEIGHTS
        tier = draw(st.integers(0, 1))
        if kind == L.JNL_KIND_ARENA:
            nb = draw(st.integers(1, 3))
            e = L.make_entry(kind=kind, generation=GEN_OLD, pid=900 + slot, tier=tier,
                             start_time=slot + 1, bytes_=nb * block_bytes,
                             objs=[(0x200 + slot, i) for i in range(nb)])
        else:
            e = L.make_entry(kind=kind, generation=GEN_OLD, pid=900 + slot, tier=tier,
                             start_time=slot + 1, bytes_=0, objs=[VAULT])
        old_entries[slot] = e
    ops = draw(st.lists(op_st, max_size=40))
    return conns, block_bytes, old_a, old_w, old_entries, ops


def _run(scn):
    conns, B, old_a, old_w, old_entries, ops = scn
    f = L.new_file(0)
    for slot, e in old_entries.items():
        L.put(f, slot, e)
    m = Model(f, B, conns, old_a, old_w, dict(old_entries))
    m.check()
    for op in ops:
        if op[0] == "grant":
            m.grant(op[1], op[2], op[3])
        elif op[0] == "trim":
            m.trim(op[1], op[2])
        elif op[0] == "weights":
            m.weights(op[1])
        else:
            m.close(op[1])
        m.check()
    return m


@settings(max_examples=300, deadline=None)
@given(scn=scenario_st())
def test_accounting_matches_reference(scn):
    """Property 2: 任意操作序列中，任意时刻日志解码结果与参考账目模型一致。"""
    _run(scn)


@settings(max_examples=300, deadline=None)
@given(scn=scenario_st())
def test_accounting_zero_after_release_all(scn):
    """Property 2: 序列末尾关闭全部连接并清除全部旧代条目后，日志为空、账目为 0。"""
    m = _run(scn)
    for c in range(NCONN):
        m.close(c)
        m.check()
    # 关闭后当前代不再持有任何槽位
    assert not m.used
    assert not m.wproc
    # 旧代条目由恢复流程清除（old_entry_clear：jnl_clear + 清 jslot_old）
    for slot in list(m.old_entries):
        L.clear(m.f, slot)
        del m.old_entries[slot]
        m.old.discard(slot)
        m.check()
    s = L.decode(m.f)
    assert s.nentries == 0
    assert s.legacy[0] == 0 and s.legacy[1] == 0
    for c in range(2):
        h = m.f.copy[c].hdr
        assert h.total_bytes[0] == 0 and h.total_bytes[1] == 0
