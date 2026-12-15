"""Feature: aimem-restart-reclaim, Property 9: old usage always equals the sum of remaining old entries
Decode a random old journal into legacy[2] and an entry table; then, in a random sequence, clear old entries (simulating a successful CLEAR/KILL,
matching old_entry_clear: jnl_clear and subtract the entry's bytes from legacy[tier], floor 0) or keep them (KEEP/WAIT/failed kill, unchanged).
After each step:
  1) the Python model's legacy[tier] equals the sum of remaining old entries' bytes;
  2) re-running jnl_decode gives an equal legacy (entries corrupt in both copies are unreadable and not counted into legacy,
     their bytes appearing only in unattributed, so they are excluded from this comparison);
  3) a cleared entry's slot (jslot_old set false) can be reused: jnl_put into it, then decode reads the new entry.
**Validates: Requirements 3.4, 5.4**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# byte offset of the bytes field within an entry: valid4 kind4 seq8 generation8 pid4 tier4 start_time8 -> 40
BYTES_FIELD_OFF = 40

# one step: clear / keep, index taken modulo the remaining old entries
step_st = st.tuples(st.sampled_from(["clear", "keep"]), st.integers(0, 10**6))


def _corrupt_both(f, slots):
    """corrupt the bytes field in both copies of the given slot (crc mismatch), making the entry unreadable."""
    b = L.file_bytes(f)
    for s in slots:
        for c in range(2):
            b[L.entry_offset(c, s) + BYTES_FIELD_OFF] ^= 0xFF
    return L.file_from_bytes(b)


def _model_legacy(old):
    """sum the bytes per tier over the remaining old entries (slot -> entry)."""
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
    # pick some slots to corrupt in both copies (unreadable entries)
    keys = sorted(state)
    bad = {keys[p % len(keys)] for p in corrupt_pick} if keys else set()
    if bad:
        f = _corrupt_both(f, bad)

    s = L.decode(f)
    assert s.ncorrupt == len(bad)
    # old-entry table: slot -> entry content; jslot_old is the set of those slots
    old = {s.slot[i]: s.entry[i] for i in range(s.nentries)}
    assert set(old) == set(state) - bad
    jslot_old = set(old)
    legacy = [s.legacy[0], s.legacy[1]]       # the initial value of the driver's g.legacy
    assert legacy == _model_legacy(old)

    for op, pick in steps:
        if op == "clear" and old:
            slot = sorted(old)[pick % len(old)]
            e = old.pop(slot)
            # matching old_entry_clear: clear the journal slot, set jslot_old false, subtract bytes from legacy (floor 0)
            L.clear(f, slot)
            jslot_old.discard(slot)
            legacy[e.tier] = legacy[e.tier] - e.bytes if legacy[e.tier] > e.bytes else 0
        # keep: no change

        # 1) the model legacy equals the sum of remaining old entries
        assert legacy == _model_legacy(old)
        # 2) the re-decoded legacy matches the model, the remaining entry set matches, the corrupt count is unchanged
        d = L.decode(f)
        assert d.ncorrupt == len(bad)
        assert [d.legacy[0], d.legacy[1]] == legacy
        assert {d.slot[i] for i in range(d.nentries)} == set(old)
        assert jslot_old == set(old)

    # 3) a cleared slot (no longer held by an old generation) can be reused: after a put, a new entry decodes and old entries are unaffected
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
