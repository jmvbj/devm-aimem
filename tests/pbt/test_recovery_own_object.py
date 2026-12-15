"""Feature: aimem-restart-reclaim, Property 13: your own objects do not count as old objects
For any mapping table, old-entry object set, and Own_Object set:
a mapping is RM_HOLDS only when it belongs to the old-entry objects and not to Own_Object;
a mapping that hits only Own_Object is RM_FREE; when the read-failed flag is set it is always RM_ERROR.
**Validates: Requirements 4.5**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

# a small value domain, to ensure heavy overlap among the three sets
_id = st.tuples(st.integers(0, 5), st.integers(0, 5))
_ids = st.lists(_id, max_size=12)


def _ref(obj, mapped, own, read_failed):
    """Python reference implementation."""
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
    """when Own_Object covers every old-entry object, the result is never HOLDS regardless of the mapping."""
    assert L.recovery_holds(obj, mapped, list(obj), 0) == L.RM_FREE


@settings(max_examples=300, deadline=None)
@given(obj=_ids, mapped=_ids, own=_ids)
def test_read_failed_always_error(obj, mapped, own):
    assert L.recovery_holds(obj, mapped, own, 1) == L.RM_ERROR