"""Feature: aimem-restart-reclaim, Property 4.6: 准入计入全部旧占用
对随机账目（pool/safety_reserved/used_safety/used_bg/legacy[2]/unattr[2]）与随机请求，
用 Python 参考实现对照 C 的 recovery_free_bytes 与 recovery_admit：
  free = pool - (used_safety + used_bg + legacy 全部 + unattr 全部)，饱和于 0；
  后台层：used_bg + legacy[0] + unattr[0] + bytes > pool - safety_reserved（下限 0）则 NOMEM，否则看 free；
  安全层：free >= bytes 为 OK；used_safety + legacy[1] + unattr[1] + bytes > pool 为 NOMEM；否则 AGAIN。
并断言单调性：增加任一旧占用不会使结果从拒绝变为接受，free_bytes 不增。
**Validates: Requirements 2.2, 2.8**
"""
from hypothesis import given, settings, strategies as st
import aimem_logic as L

U64 = L.U64_MAX
TIER_BG, TIER_SAFETY = 0, 1


def sat(x):
    """参考实现的饱和：Python 整数无溢出，最终按 2^64-1 截断（等价于逐步饱和加法）。"""
    return min(x, U64)


def ref_free(pool, used_safety, used_bg, legacy, unattr):
    used = sat(used_safety + used_bg + sum(legacy) + sum(unattr))
    return 0 if used >= pool else pool - used


def ref_admit(pool, reserved, used_safety, used_bg, legacy, unattr, tier, nbytes):
    freeb = ref_free(pool, used_safety, used_bg, legacy, unattr)
    if tier == TIER_BG:
        cap = pool - reserved if pool > reserved else 0
        bg_used = sat(used_bg + legacy[0] + unattr[0])
        if sat(bg_used + nbytes) > cap:
            return L.RA_NOMEM
        return L.RA_OK if freeb >= nbytes else L.RA_NOMEM
    if freeb >= nbytes:
        return L.RA_OK
    sf_used = sat(used_safety + legacy[1] + unattr[1])
    if sat(sf_used + nbytes) > pool:
        return L.RA_NOMEM
    return L.RA_AGAIN


# 数值策略：混合小值（便于命中边界）、中等值与全范围（触发饱和）
small = st.integers(0, 1 << 12)
mid = st.integers(0, 1 << 40)
big = st.one_of(L.u64, st.just(U64), st.just(U64 - 1))
val = st.one_of(small, mid, big)


@st.composite
def acct_st(draw):
    """返回账目各字段与请求；pool 附近的值被刻意偏好，使边界被频繁命中。"""
    pool = draw(st.one_of(small, mid, big))
    reserved = draw(st.one_of(val, st.integers(0, pool)))
    us, ub = draw(val), draw(val)
    legacy = (draw(val), draw(val))
    unattr = (draw(val), draw(val))
    tier = draw(st.sampled_from([TIER_BG, TIER_SAFETY, TIER_SAFETY, 2, 7]))  # 非 0 值均按安全层处理
    nbytes = draw(st.one_of(val, st.integers(0, pool)))
    return pool, reserved, us, ub, legacy, unattr, tier, nbytes


def mk(pool, reserved, us, ub, legacy, unattr):
    return L.make_acct(pool, reserved, us, ub, legacy, unattr)


@settings(max_examples=500, deadline=None)
@given(acct_st())
def test_free_and_admit_match_reference(case):
    pool, reserved, us, ub, legacy, unattr, tier, nbytes = case
    a = mk(pool, reserved, us, ub, legacy, unattr)
    assert L.recovery_free_bytes(a) == ref_free(pool, us, ub, legacy, unattr)
    assert L.recovery_admit(a, tier, nbytes) == \
        ref_admit(pool, reserved, us, ub, legacy, unattr, tier, nbytes)


# 4 个旧占用字段的下标：legacy[0], legacy[1], unattr[0], unattr[1]
@settings(max_examples=500, deadline=None)
@given(acct_st(), st.integers(0, 3), val)
def test_monotonic_in_legacy(case, which, delta):
    pool, reserved, us, ub, legacy, unattr, tier, nbytes = case
    leg, una = list(legacy), list(unattr)
    tgt = leg if which < 2 else una
    idx = which % 2
    tgt[idx] = sat(tgt[idx] + delta)  # 增加某项旧占用（饱和）
    a0 = mk(pool, reserved, us, ub, legacy, unattr)
    a1 = mk(pool, reserved, us, ub, tuple(leg), tuple(una))
    # free_bytes 不增
    assert L.recovery_free_bytes(a1) <= L.recovery_free_bytes(a0)
    # 严格度排序 OK < AGAIN < NOMEM（按宽松到严格排序）：增加占用后结果只能变严
    rank = {L.RA_OK: 0, L.RA_AGAIN: 1, L.RA_NOMEM: 2}
    r0 = rank[L.recovery_admit(a0, tier, nbytes)]
    r1 = rank[L.recovery_admit(a1, tier, nbytes)]
    assert r1 >= r0, "增加旧占用后准入结果变宽松"
    # 明确断言：拒绝不会变为接受
    if L.recovery_admit(a0, tier, nbytes) != L.RA_OK:
        assert L.recovery_admit(a1, tier, nbytes) != L.RA_OK
