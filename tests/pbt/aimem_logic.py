"""ctypes wrapper and Hypothesis strategies for the aimem pure-logic library (shared by every property test under tests/pbt).

Loads build/host/libaimem_logic.so (built by `make host-logic`); the struct layouts match
src/journal.h and src/recovery.h exactly, checked with sizeof assertions at load time, so any layout drift fails immediately.
"""
import ctypes
import os
from ctypes import (c_int, c_int32, c_size_t, c_uint32, c_uint64, c_void_p,
                    POINTER, Structure)

from hypothesis import strategies as st

# ---------------------------------------------------------------- constants (matching journal.h)
JNL_MAGIC = 0x4A4D4941
JNL_LOST_MAGIC = 0x544C4D41
JNL_VERSION = 2
JNL_ENTRY_VALID = 0x56414C44
JNL_ARENA_SLOTS = 128
JNL_WEIGHT_SLOTS = 64
JNL_SLOTS = JNL_ARENA_SLOTS + JNL_WEIGHT_SLOTS
JNL_MAX_OBJ = 32
JNL_KIND_ARENA = 0
JNL_KIND_WEIGHTS = 1
JNL_TIERS = 2
U64_MAX = (1 << 64) - 1

# recovery.h enums
RF_ABSENT, RF_PRESENT = 0, 1
RM_FREE, RM_HOLDS, RM_ERROR = 0, 1, 2
RD_WAIT, RD_KEEP, RD_CLEAR, RD_KILL = 0, 1, 2, 3
RA_OK, RA_NOMEM, RA_AGAIN = 0, 1, 2


# ---------------------------------------------------------------- structs
class JnlObj(Structure):
    _fields_ = [("dev", c_uint64), ("ino", c_uint64)]


class JnlEntry(Structure):
    _fields_ = [
        ("valid", c_uint32), ("kind", c_uint32),
        ("seq", c_uint64), ("generation", c_uint64),
        ("pid", c_int32), ("tier", c_uint32),
        ("start_time", c_uint64), ("bytes", c_uint64),
        ("nobj", c_uint32), ("reserved", c_uint32),
        ("obj", JnlObj * JNL_MAX_OBJ),
        ("blockmap", c_uint64),
        ("crc", c_uint64),
    ]


class JnlHeader(Structure):
    _fields_ = [
        ("magic", c_uint32), ("version", c_uint32),
        ("size", c_uint32), ("reserved", c_uint32),
        ("seq", c_uint64),
        ("total_bytes", c_uint64 * 2),
        ("unattributed", c_uint64 * 2),
        ("crc", c_uint64),
    ]


class JnlCopy(Structure):
    _fields_ = [("hdr", JnlHeader), ("e", JnlEntry * JNL_SLOTS)]


class JnlLost(Structure):
    _fields_ = [("magic", c_uint32), ("count", c_uint32), ("crc", c_uint64)]


class JnlFile(Structure):
    _fields_ = [("copy", JnlCopy * 2), ("lost", JnlLost)]


class JnlSummary(Structure):
    _fields_ = [
        ("header_ok", c_int),
        ("lost_count", c_uint32),
        ("nentries", c_uint32),
        ("slot", c_uint32 * JNL_SLOTS),
        ("entry", JnlEntry * JNL_SLOTS),
        ("ncorrupt", c_uint32),
        ("legacy", c_uint64 * 2),
        ("unattributed", c_uint64 * 2),
    ]


class RfFacts(Structure):
    _fields_ = [("exist", c_int), ("start_time", c_uint64), ("maps", c_int)]


class RcAcct(Structure):
    _fields_ = [
        ("pool_bytes", c_uint64), ("safety_reserved", c_uint64),
        ("used_safety", c_uint64), ("used_bg", c_uint64),
        ("legacy", c_uint64 * 2), ("unattr", c_uint64 * 2),
    ]


# ---------------------------------------------------------------- load the shared library
def _find_lib():
    env = os.environ.get("AIMEM_LOGIC_SO")
    if env:
        return env
    here = os.path.dirname(os.path.abspath(__file__))
    return os.path.normpath(os.path.join(here, "..", "..", "build", "host", "libaimem_logic.so"))


LIB_PATH = _find_lib()
if not os.path.exists(LIB_PATH):
    raise FileNotFoundError(f"{LIB_PATH} not found; run make host-logic in the project root first")
lib = ctypes.CDLL(LIB_PATH)

# layout check (matching journal.h's _Static_assert)
assert ctypes.sizeof(JnlObj) == 16
assert ctypes.sizeof(JnlEntry) == 584
assert ctypes.sizeof(JnlHeader) == 64
assert ctypes.sizeof(JnlLost) == 16
assert ctypes.sizeof(JnlCopy) == 64 + 584 * JNL_SLOTS

_pf = POINTER(JnlFile)
lib.jnl_fnv1a.argtypes = [c_void_p, c_size_t]
lib.jnl_fnv1a.restype = c_uint64
lib.jnl_entry_crc.argtypes = [POINTER(JnlEntry)]
lib.jnl_entry_crc.restype = c_uint64
lib.jnl_header_crc.argtypes = [POINTER(JnlHeader)]
lib.jnl_header_crc.restype = c_uint64
lib.jnl_lost_crc.argtypes = [POINTER(JnlLost)]
lib.jnl_lost_crc.restype = c_uint64
lib.jnl_put.argtypes = [_pf, c_uint32, POINTER(JnlEntry)]
lib.jnl_put.restype = None
lib.jnl_clear.argtypes = [_pf, c_uint32]
lib.jnl_clear.restype = None
lib.jnl_set_unattributed.argtypes = [_pf, POINTER(c_uint64 * 2)]
lib.jnl_set_unattributed.restype = None
lib.jnl_init.argtypes = [_pf, c_uint32]
lib.jnl_init.restype = None
lib.jnl_decode.argtypes = [_pf, c_uint64, POINTER(JnlSummary)]
lib.jnl_decode.restype = None

lib.recovery_identity_ok.argtypes = [POINTER(JnlEntry), POINTER(RfFacts)]
lib.recovery_identity_ok.restype = c_int
lib.recovery_decide.argtypes = [POINTER(JnlEntry), POINTER(RfFacts), c_uint64, c_uint64]
lib.recovery_decide.restype = c_int
lib.recovery_holds.argtypes = [POINTER(JnlObj), c_uint32, POINTER(JnlObj), c_uint32,
                               POINTER(JnlObj), c_uint32, c_int]
lib.recovery_holds.restype = c_int
lib.recovery_free_bytes.argtypes = [POINTER(RcAcct)]
lib.recovery_free_bytes.restype = c_uint64
lib.recovery_admit.argtypes = [POINTER(RcAcct), c_uint32, c_uint64]
lib.recovery_admit.restype = c_int
# PCI BAR journal-corruption guard (recovery.h: rc_bar_*)
RC_BLK_FREE, RC_BLK_OLD, RC_BLK_UNK = 0, 1, 2
lib.rc_bar_guard_active.argtypes = [POINTER(c_uint64 * 2), c_int]
lib.rc_bar_guard_active.restype = c_int
lib.rc_bar_block_class.argtypes = [c_uint32, c_uint64, c_int]
lib.rc_bar_block_class.restype = c_int
lib.rc_bar_audit_allow.argtypes = [c_uint64, c_uint64, c_uint64]
lib.rc_bar_audit_allow.restype = c_int
# PCI BAR journal-corruption guard (recovery.h: rc_bar_*)
RC_BLK_FREE, RC_BLK_OLD, RC_BLK_UNK = 0, 1, 2
lib.rc_bar_guard_active.argtypes = [POINTER(c_uint64 * 2), c_int]
lib.rc_bar_guard_active.restype = c_int
lib.rc_bar_block_class.argtypes = [c_uint32, c_uint64, c_int]
lib.rc_bar_block_class.restype = c_int
lib.rc_bar_audit_allow.argtypes = [c_uint64, c_uint64, c_uint64]
lib.rc_bar_audit_allow.restype = c_int


# ---------------------------------------------------------------- convenience wrappers
def new_file(lost_count=0):
    """create and initialize an empty journal (~231KB on the heap)."""
    f = JnlFile()
    lib.jnl_init(ctypes.byref(f), lost_count)
    return f


def make_entry(kind=0, generation=0, pid=0, tier=0, start_time=0, bytes_=0, objs=(), blockmap=0):
    """build a jnl_entry_t from Python values (valid/seq/crc are set by jnl_put, not here)."""
    e = JnlEntry()
    e.kind, e.generation, e.pid, e.tier = kind, generation, pid, tier
    e.start_time, e.bytes, e.nobj = start_time, bytes_, len(objs)
    e.blockmap = blockmap
    for i, (d, n) in enumerate(objs):
        e.obj[i].dev, e.obj[i].ino = d, n
    return e


def entry_key(e):
    """a comparable tuple of the entry contents (ignoring valid, seq, crc, reserved, and object slots beyond nobj)."""
    return (e.kind, e.generation, e.pid, e.tier, e.start_time, e.bytes, e.nobj, e.blockmap,
            tuple((e.obj[i].dev, e.obj[i].ino) for i in range(e.nobj)))


def put(f, slot, e):
    lib.jnl_put(ctypes.byref(f), slot, ctypes.byref(e))


def clear(f, slot):
    lib.jnl_clear(ctypes.byref(f), slot)


def set_unattributed(f, ua0, ua1):
    arr = (c_uint64 * 2)(ua0, ua1)
    lib.jnl_set_unattributed(ctypes.byref(f), ctypes.byref(arr))


def decode(f, pool_capacity=U64_MAX):
    s = JnlSummary()
    lib.jnl_decode(ctypes.byref(f), pool_capacity, ctypes.byref(s))
    return s


def summary_entries(s):
    """decode result -> {slot: entry_key}."""
    return {s.slot[i]: entry_key(s.entry[i]) for i in range(s.nentries)}


def clone_file(f):
    """make a byte copy of a journal."""
    g = JnlFile()
    ctypes.memmove(ctypes.byref(g), ctypes.byref(f), ctypes.sizeof(JnlFile))
    return g


def file_bytes(f):
    return bytearray(ctypes.string_at(ctypes.byref(f), ctypes.sizeof(JnlFile)))


def file_from_bytes(b):
    g = JnlFile()
    assert len(b) == ctypes.sizeof(JnlFile)
    ctypes.memmove(ctypes.byref(g), bytes(b), len(b))
    return g


# field offsets, for byte-level corruption
SIZEOF_FILE = ctypes.sizeof(JnlFile)
SIZEOF_COPY = ctypes.sizeof(JnlCopy)
SIZEOF_ENTRY = ctypes.sizeof(JnlEntry)
SIZEOF_HEADER = ctypes.sizeof(JnlHeader)


def entry_offset(copy, slot):
    """the byte offset of a given copy's given slot entry within jnl_file_t."""
    return copy * SIZEOF_COPY + SIZEOF_HEADER + slot * SIZEOF_ENTRY


def header_offset(copy):
    return copy * SIZEOF_COPY


def recovery_decide(e, facts, now_ms, grace_end_ms):
    return lib.recovery_decide(ctypes.byref(e), ctypes.byref(facts), now_ms, grace_end_ms)


def recovery_identity_ok(e, facts):
    return lib.recovery_identity_ok(ctypes.byref(e), ctypes.byref(facts))


def recovery_holds(obj, mapped, own, read_failed=0):
    """obj/mapped/own are [(dev, ino), ...]."""
    def arr(xs):
        a = (JnlObj * max(len(xs), 1))()
        for i, (d, n) in enumerate(xs):
            a[i].dev, a[i].ino = d, n
        return a
    o, m, w = arr(obj), arr(mapped), arr(own)
    return lib.recovery_holds(o, len(obj), m, len(mapped), w, len(own), read_failed)


def make_acct(pool, reserved, used_safety, used_bg, legacy=(0, 0), unattr=(0, 0)):
    a = RcAcct()
    a.pool_bytes, a.safety_reserved = pool, reserved
    a.used_safety, a.used_bg = used_safety, used_bg
    a.legacy[0], a.legacy[1] = legacy
    a.unattr[0], a.unattr[1] = unattr
    return a


def recovery_free_bytes(a):
    return lib.recovery_free_bytes(ctypes.byref(a))


def recovery_admit(a, tier, nbytes):
    return lib.recovery_admit(ctypes.byref(a), tier, nbytes)


# ---------------------------------------------------------------- Hypothesis strategies
u32 = st.integers(0, 2**32 - 1)
u64 = st.integers(0, U64_MAX)
# upper bound on byte count: keeps up to 192 entries summing below 2^63, avoiding saturation (use u64 separately when saturation is wanted)
small_bytes = st.integers(0, 2**40)

obj_st = st.tuples(u64, u64)


@st.composite
def entry_st(draw, tier=None, kind=None, max_obj=JNL_MAX_OBJ, bytes_st=small_bytes):
    """random valid entry contents (tier must be < JNL_TIERS, nobj <= JNL_MAX_OBJ)."""
    t = draw(st.integers(0, JNL_TIERS - 1)) if tier is None else tier
    k = draw(st.integers(0, 1)) if kind is None else kind
    objs = draw(st.lists(obj_st, max_size=max_obj))
    return make_entry(
        kind=k,
        generation=draw(u64),
        pid=draw(st.integers(-(2**31), 2**31 - 1)),
        tier=t,
        start_time=draw(u64),
        bytes_=draw(bytes_st),
        objs=objs,
        blockmap=draw(u64),
    )


# a slot -> entry dict, as a "valid journal state"
slot_st = st.integers(0, JNL_SLOTS - 1)


def state_st(max_entries=24, **kw):
    return st.dictionaries(slot_st, entry_st(**kw), max_size=max_entries)


def build_file(state, ua=(0, 0), lost_count=0):
    """build a journal from a {slot: entry} state and write unattributed."""
    f = new_file(lost_count)
    for slot, e in state.items():
        put(f, slot, e)
    if ua != (0, 0):
        set_unattributed(f, *ua)
    return f


@st.composite
def facts_st(draw):
    return _mk_facts(draw(st.integers(0, 1)), draw(u64), draw(st.integers(0, 2)))


def _mk_facts(exist, start, maps):
    r = RfFacts()
    r.exist, r.start_time, r.maps = exist, start, maps
    return r


def make_facts(exist, start_time, maps):
    return _mk_facts(exist, start_time, maps)
