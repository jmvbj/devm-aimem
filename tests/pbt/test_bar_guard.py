"""PCI BAR 日志损坏保护的纯决策函数（recovery.h：rc_bar_guard_active / rc_bar_block_class / rc_bar_audit_allow）。
属性：
  1. 保护生效 <=> lost_unacked 非 0 或 unattr[0] | unattr[1] 非 0（即 unattr[0] + unattr[1] > 0）；
  2. 块去向：被声明的块（idx < 64 且位图置位）恒为 OLD；其余块在保护关闭时为 FREE，开启时为 UNK；
     保护开启时没有任何块被判为 FREE（不会把无法确认空闲的块放回池）；
  3. 审计限频：从未写过（last = 0）必允许；否则当且仅当 now >= last 且 now - last >= interval。
**Validates: 日志损坏保护（unattr + lost_unacked 条件、块去向、审计限频）**
"""
import ctypes
from hypothesis import given, settings, strategies as st
import aimem_logic as L

U64 = L.U64_MAX
val = st.one_of(st.just(0), st.integers(0, 1 << 12), L.u64)


def guard(un, lost):
    arr = (ctypes.c_uint64 * 2)(*un)
    return L.lib.rc_bar_guard_active(ctypes.byref(arr), lost)


@settings(max_examples=500, deadline=None)
@given(st.tuples(val, val), st.integers(0, 1))
def test_guard_condition(un, lost):
    expect = 1 if (lost or un[0] > 0 or un[1] > 0) else 0
    assert guard(un, lost) == expect
    # unattr 之和在 64 位上溢出时也不能漏判：任一项非 0 即生效
    if un[0] + un[1] > U64:
        assert guard(un, 0) == 1


def test_guard_null_unattr():
    assert L.lib.rc_bar_guard_active(None, 0) == 0
    assert L.lib.rc_bar_guard_active(None, 1) == 1


@settings(max_examples=500, deadline=None)
@given(st.integers(0, 200), L.u64, st.integers(0, 1))
def test_block_class(idx, held, g):
    c = L.lib.rc_bar_block_class(idx, held, g)
    if idx < 64 and (held >> idx) & 1:
        assert c == L.RC_BLK_OLD
    elif g:
        assert c == L.RC_BLK_UNK
    else:
        assert c == L.RC_BLK_FREE
    if g:
        assert c != L.RC_BLK_FREE


@settings(max_examples=500, deadline=None)
@given(val, val, val)
def test_audit_allow(last, now, interval):
    got = L.lib.rc_bar_audit_allow(last, now, interval)
    if last == 0:
        assert got == 1
    elif now < last:
        assert got == 0
    else:
        assert got == (1 if now - last >= interval else 0)
