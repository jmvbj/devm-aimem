"""Feature: aimem-restart-reclaim, Property 3: an interrupted write never produces a mixed entry
jnl_put's write order (each copy: valid=0 -> contents and crc written byte by byte -> valid=VALID; A then B;
then headers A and B rewritten in turn) truncated at any interruption point: the decoded target-slot entry must equal the old entry or the new entry,
never mixed content; when there was no old entry, it can only be "absent" or the new entry.
The interruption is simulated by patching a byte snapshot, without modifying src/ or aimem_logic.py.
**Validates: Requirements 2.4**
"""
import ctypes
import struct
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# the entry content region (kind..crc) byte range within an entry; valid is the entry's first 4-byte word, treated as atomic as a single 32-bit write
CONTENT_OFF = 4
CONTENT_LEN = L.SIZEOF_ENTRY - CONTENT_OFF
VALID_BYTES = struct.pack("<I", L.JNL_ENTRY_VALID)
ZERO4 = b"\x00\x00\x00\x00"

# interruption-point stage numbers
# 0/3: copy A/B valid=0 written; 1/4: k-byte prefix of the copy content written (valid still 0); 2/5: valid=VALID written
# 6/7: k-byte prefix of header A/B written
def _stage_k_max(stage):
    if stage in (1, 4):
        return CONTENT_LEN
    if stage in (6, 7):
        return L.SIZEOF_HEADER
    return 0

def _patch_entry(cur, nb, copy, slot, stage_in_copy, k):
    """patch cur according to one copys write stage."""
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
    """return the file bytes when interrupted at (stage, k): all earlier stages complete, the current stage only k bytes done."""
    cur = bytearray(ob)
    # copy A entry
    if stage <= 2:
        _patch_entry(cur, nb, 0, slot, stage, k)
        return cur
    _patch_entry(cur, nb, 0, slot, 2, 0)
    # copy B entry
    if stage <= 5:
        _patch_entry(cur, nb, 1, slot, stage - 3, k)
        return cur
    _patch_entry(cur, nb, 1, slot, 2, 0)
    # headers
    if stage == 6:
        _patch_header(cur, nb, 0, k)
        return cur
    _patch_header(cur, nb, 0, L.SIZEOF_HEADER)
    _patch_header(cur, nb, 1, k)
    return cur

def _setup(others, slot, old, new):
    """build the old file bytes (the target slot may have no old entry) and the bytes after writing the new entry."""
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
    # target slot: if an old entry existed it must be old or new; if none existed it may be absent (a half-written slot is discarded) or new
    if slot in got:
        assert got[slot] in allowed, f"mixed entry: stage={stage} k={k} got={got[slot]}"
    else:
        assert old is None, f"old entry lost: stage={stage} k={k}"
    # other slots are unaffected
    for s2, e2 in others.items():
        if s2 != slot:
            assert got.get(s2) == L.entry_key(e2), f"another slot corrupted: slot={s2}"
    # a header must still be usable (A and B are not corrupted at the same time)
    assert s.header_ok == 1

stage_st = st.integers(0, 7)

@st.composite
def point_st(draw):
    stage = draw(stage_st)
    kmax = _stage_k_max(stage)
    # favor boundaries: 0, full length, and random byte positions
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
    """for the same (old, new) pair, iterate all write steps of copies A and B (including every byte prefix)."""
    ob, nb = _setup({}, slot, old, new)
    for stage in range(8):
        step = 1 if stage in (0, 2, 3, 5) else 7  # content/header ranges step by 7 bytes + the end, to bound runtime
        kmax = _stage_k_max(stage)
        ks = sorted(set(list(range(0, kmax + 1, step)) + [kmax]))
        for k in ks:
            _check(ob, nb, {}, slot, old, new, stage, k)

def test_exhaustive_every_byte_fixed_example():
    """fixed example: iterate every interruption point byte by byte (an old entry exists)."""
    old = L.make_entry(kind=0, generation=1, pid=11, tier=0, start_time=5, bytes_=100, objs=[(1, 2), (3, 4)])
    new = L.make_entry(kind=1, generation=2, pid=22, tier=1, start_time=9, bytes_=200, objs=[(7, 8)])
    ob, nb = _setup({}, 5, old, new)
    for stage in range(8):
        for k in range(_stage_k_max(stage) + 1):
            _check(ob, nb, {}, 5, old, new, stage, k)
