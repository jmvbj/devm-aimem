"""Feature: aimem-restart-reclaim, Property 2: the journal agrees with the accounts
Modeled on devm_aimem.c's real write semantics:
  - jslot_alloc / jslot_release: a slot is allocated at the lowest index that is "unused by the current generation and unused by old generations",
    arenas use [0,128), weights use [128,192);
  - grant: take an arena slot first (no free slot -> EAGAIN, state unchanged), create blocks one by one, and on failure arena_trim rolls back to
    first_block; on success, arena_jnl_sync;
  - arena_trim: arena_jnl_sync only when the block count changes (n>0) or reaches 0;
  - arena_jnl_sync: return if jslot<0; at 0 blocks release (jnl_clear); otherwise jnl_put(bytes=nblocks*block_bytes, obj=block list);
  - wslot_acquire / wslot_release: reference-counted by (pid,start_time), the first does jnl_put(bytes=0, obj=[vault]),
    and jnl_clear only when the last reference is released;
  - closing a connection: arena_destroy (trim to 0) + wslot_release.
The reference accounting model records only each holder's block count/bytes/tier, run in parallel with the real jnl_put/jnl_clear.
At any moment the per-tier legacy sum from jnl_decode == the reference model's sum of holder bytes, and both headers' total_bytes agree;
after everything is released at the end of the sequence (including clearing old-generation entries), it is 0.
**Validates: Requirements 1.2, 1.3, 1.5, 1.6, 1.7**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

GEN_NOW = 7777        # current-generation driver start time
GEN_OLD = 1111        # old generation
VAULT = (0xABCD, 0x1234)   # weight vault object dev/ino
NCONN = 5
PIDS = (101, 102, 103)    # a few pids, so several connections share one process's weight slot


def _start(pid):
    """start_time is uniquely determined by pid (simulating the kernel-reported value)."""
    return pid * 1000 + 5


class Model:
    """a reference model of the driver state that also drives the real journal."""

    def __init__(self, f, block_bytes, conns, old_arena, old_weights, old_entries):
        self.f = f
        self.B = block_bytes
        self.conns = conns            # [(pid, tier)]
        self.used = set()             # jslot_used
        self.old = set(old_arena) | set(old_weights)   # jslot_old
        self.old_entries = old_entries  # {slot: entry}, old-generation entries (until cleared)
        self.arena = [dict(slot=-1, objs=[]) for _ in conns]
        self.wslot = [-1] * len(conns)
        self.wproc = {}               # (pid,start) -> dict(slot, refs, tier)
        self.next_obj = 1

    # ---- slots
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
                return           # EAGAIN, state unchanged
        first = len(a["objs"])
        for k in range(add):
            if fail_after is not None and k == fail_after:
                self.trim(c, first)   # roll back on failure
                return
            a["objs"].append((0x100, self.next_obj))
            self.next_obj += 1
        self.sync(c)

    # ---- weights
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

    # ---- reference accounting
    def holder_bytes(self):
        """each holders (arena connection, old-generation entry) bytes summed per tier; weight entries are 0 bytes."""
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
        # entries match item by item (slot, content, object list)
        assert L.summary_entries(s) == self.expected_entries()
        # slots do not conflict (current generation vs old)
        assert not (self.used & self.old)
        # the per-tier legacy sum equals the reference model's sum of holder bytes
        ref = self.holder_bytes()
        assert [s.legacy[0], s.legacy[1]] == ref
        # both headers' total_bytes agree and equal the reference, with valid crc
        for c in range(2):
            h = self.f.copy[c].hdr
            assert h.crc == L.lib.jnl_header_crc(L.ctypes.byref(h))
            assert [h.total_bytes[0], h.total_bytes[1]] == ref


# ---------------------------------------------------------------- strategies
arena_slot_st = st.integers(0, L.JNL_ARENA_SLOTS - 1)
weight_slot_st = st.integers(L.JNL_ARENA_SLOTS, L.JNL_SLOTS - 1)


def _slots_st(slot_st, rng):
    """old-generation occupied slots: sparse or nearly full (to trigger the no-free-slot EAGAIN)."""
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
    """Property 2: in any operation sequence, the journal decode result matches the reference accounting model at every moment."""
    _run(scn)


@settings(max_examples=300, deadline=None)
@given(scn=scenario_st())
def test_accounting_zero_after_release_all(scn):
    """Property 2: after closing all connections and clearing all old-generation entries at the end, the journal is empty and the accounts are 0."""
    m = _run(scn)
    for c in range(NCONN):
        m.close(c)
        m.check()
    # after closing, the current generation holds no slots
    assert not m.used
    assert not m.wproc
    # old-generation entries are cleared by the recovery flow (old_entry_clear: jnl_clear + clear jslot_old)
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
