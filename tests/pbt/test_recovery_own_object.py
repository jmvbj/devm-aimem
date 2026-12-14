"""Feature: aimem-restart-reclaim, Property 13: 自己的对象不算旧对象
对任意映射表、旧条目对象集合与 Own_Object 集合：
映射项同时属于旧条目对象且不属于 Own_Object 时才为 RM_HOLDS；
仅命中 Own_Object 的映射为 RM_FREE；读取失败标志为真时必为 RM_ERROR。
**Validates: Requirements 4.5**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# 小值域，保证三个集合之间有大量重叠
_id = st.tuples(st.integers(0, 5), st.integers(0, 5))
_ids = st.lists(_id, max_size=12)


def _ref(obj, mapped, own, read_failed):
    """Python 参考实现。"""
    if read_failed:
        return L.RM_ERROR
    o, w = set(obj), set(own)
    for m in mapped:
        if m in o and m not in w:
            return L.RM_HOLDS
    return L.RM_FREE


@settings(max_examples=500, deadline=None)
@given(obj=_ids, mapped=_ids, own=_ids, rf=st.integers(0, 1))
def test_own_object_not_old(obj, mapped, own, rf):
    assert L.recovery_holds(obj, mapped, own, rf) == _ref(obj, mapped, own, rf)


@settings(max_examples=300, deadline=None)
@given(obj=_ids, mapped=_ids)
def test_only_own_hits_is_free(obj, mapped):
    """Own_Object 覆盖全部旧条目对象时，无论映射如何都不应为 HOLDS。"""
    assert L.recovery_holds(obj, mapped, list(obj), 0) == L.RM_FREE


@settings(max_examples=300, deadline=None)
@given(obj=_ids, mapped=_ids, own=_ids)
def test_read_failed_always_error(obj, mapped, own):
    assert L.recovery_holds(obj, mapped, own, 1) == L.RM_ERROR