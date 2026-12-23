"""M4-S14 tests: InlineList retaining insertion, SmallList spill/drop/OOM, FixedBitSet ops & zero finders."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


def _default_compiler() -> Path:
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        return Path(sys.argv[1]).resolve()
    env_c = os.environ.get("AGNI_CLI")
    if env_c and Path(env_c).is_file():
        return Path(env_c).resolve()
    root = Path(__file__).resolve().parents[1]
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = root / build_dir / "bin" / exe
        if candidate.is_file():
            return candidate.resolve()
        candidate = root / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (root / "build-release" / "bin" / exe).resolve()


COMPILER = _default_compiler()


INLINE_LIST_SOURCE = r"""module main;

import std::atomic::Atomic;
import std::collection::inline_list::CapacityError;
import std::collection::inline_list::Full;
import std::collection::inline_list::InlineList;
import std::memory::core as memory_core;

static DROP_COUNT: Atomic<u64> = Atomic::new(0);
static DROP_LOG: Atomic<u64> = Atomic::new(0);
static ID_MASK_DROPPED: Atomic<u64> = Atomic::new(0);
static ID_DOUBLE_DROP: Atomic<u64> = Atomic::new(0);
static LINEAR_CONSUMED: Atomic<u64> = Atomic::new(0);
static LINEAR_MASK: Atomic<u64> = Atomic::new(0);
static LINEAR_DOUBLE: Atomic<u64> = Atomic::new(0);

fn reset_tracking() {
    DROP_COUNT.store(0);
    DROP_LOG.store(0);
    ID_MASK_DROPPED.store(0);
    ID_DOUBLE_DROP.store(0);
    LINEAR_CONSUMED.store(0);
    LINEAR_MASK.store(0);
    LINEAR_DOUBLE.store(0);
}

struct MoveOnly {
    id: u64;
}

fn MoveOnly::new(id: u64): Self {
    return MoveOnly { id: id };
}

drop fn MoveOnly(self: &mut MoveOnly) {
    assert(self.id < 64, "MoveOnly id out of bitmask range");
    let bit = (1 as u64) << self.id;
    let prev = ID_MASK_DROPPED.fetch_or_explicit(bit, .relaxed);
    if ((prev & bit) != 0) {
        ID_DOUBLE_DROP.store(1);
    }
    let cur = DROP_LOG.load();
    DROP_LOG.store(cur *% 100 +% self.id);
    discard DROP_COUNT.fetch_add_wrapping(1);
}

linear struct LinearToken {
    id: u64;
}

fn LinearToken::new(id: u64): Self {
    return LinearToken { id: id };
}

move fn LinearToken.consume(): u64 {
    let out = self.id;
    assert(out < 64, "LinearToken id out of bitmask range");
    let bit = (1 as u64) << out;
    let prev = LINEAR_MASK.fetch_or_explicit(bit, .relaxed);
    if ((prev & bit) != 0) {
        LINEAR_DOUBLE.store(1);
    }
    discard LINEAR_CONSUMED.fetch_add_wrapping(1);
    var spent = memory_core::Uninit<LinearToken>::new();
    unsafe {
        spent.write(move self);
    }
    return out;
}

fn test_compat_full_error() {
    var list = InlineList<i32, 2>::new();
    match list.try_push(10) {
        ok() => {},
        err(_) => assert(false, "expected ok push 10"),
    }
    match list.try_insert(0, 5) {
        ok() => {},
        err(_) => assert(false, "expected ok insert 5"),
    }
    match list.try_push(20) {
        ok() => assert(false, "expected Full on try_push"),
        err(e) => assert(e.eq(&Full {}), "expected Full eq"),
    }
    match list.try_insert(1, 7) {
        ok() => assert(false, "expected Full on try_insert"),
        err(e) => assert(e.eq(&Full {}), "expected Full eq"),
    }
    assert(list.len() == 2, "len == 2");
    assert(list[0] == 5 && list[1] == 10, "elements intact");
}

fn test_move_only_recovery() {
    reset_tracking();
    {
        var list = InlineList<MoveOnly, 3>::new();
        match list.try_push_returning(MoveOnly::new(1)) {
            ok() => {},
            err(_) => assert(false, "push 1 failed"),
        }
        match list.try_insert_returning(0, MoveOnly::new(2)) {
            ok() => {},
            err(_) => assert(false, "insert 2 at 0 failed"),
        }
        match list.try_insert_returning(1, MoveOnly::new(3)) {
            ok() => {},
            err(_) => assert(false, "insert 3 at 1 failed"),
        }
        assert(list.is_full(), "expected full");
        assert(list[0].id == 2 && list[1].id == 3 && list[2].id == 1, "order [2,3,1]");
        assert(DROP_COUNT.load() == 0, "no drops while stored");

        match list.try_push_returning(MoveOnly::new(59)) {
            ok() => assert(false, "expected CapacityError on full push"),
            err(e) => {
                assert(DROP_COUNT.load() == 0, "try_push_returning must not drop on failure");
                assert(e.value.id == 59, "recovered push value id 59");
            },
        }
        assert(DROP_COUNT.load() == 1, "recovered push value dropped once");
        assert(ID_DOUBLE_DROP.load() == 0, "no double drop after push recovery");

        match list.try_insert_returning(1, MoveOnly::new(58)) {
            ok() => assert(false, "expected CapacityError on full insert"),
            err(e) => {
                assert(DROP_COUNT.load() == 1, "try_insert_returning must not drop on failure");
                assert(e.value.id == 58, "recovered insert value id 58");
            },
        }
        assert(DROP_COUNT.load() == 2, "recovered insert value dropped once");
        assert(ID_DOUBLE_DROP.load() == 0, "no double drop after insert recovery");

        assert(list.len() == 3, "len unchanged");
        assert(list[0].id == 2 && list[1].id == 3 && list[2].id == 1, "list unchanged");
    }
    assert(DROP_COUNT.load() == 5, "total drops == 5");
    assert(ID_DOUBLE_DROP.load() == 0, "zero double drops");
    let expected_mask = ((1 as u64) << 1) | ((1 as u64) << 2) | ((1 as u64) << 3) | ((1 as u64) << 58) | ((1 as u64) << 59);
    assert(ID_MASK_DROPPED.load() == expected_mask, "exact set of dropped ids");
    assert(DROP_LOG.load() == 5958020301, "drop order [59,58,2,3,1]");
}

fn test_zero_cap_move_only() {
    reset_tracking();
    var z = InlineList<MoveOnly, 0>::new();
    assert(z.is_full(), "cap 0 is full");
    match z.try_push_returning(MoveOnly::new(41)) {
        ok() => assert(false, "cap 0 push must fail"),
        err(e) => {
            assert(DROP_COUNT.load() == 0, "cap 0 push must not drop");
            assert(e.value.id == 41, "cap 0 push recovered id 41");
        },
    }
    assert(DROP_COUNT.load() == 1, "cap 0 push dropped once");
    match z.try_insert_returning(0, MoveOnly::new(42)) {
        ok() => assert(false, "cap 0 insert must fail"),
        err(e) => {
            assert(DROP_COUNT.load() == 1, "cap 0 insert must not drop");
            assert(e.value.id == 42, "cap 0 insert recovered id 42");
        },
    }
    assert(DROP_COUNT.load() == 2, "zero cap total drops == 2");
    assert(ID_DOUBLE_DROP.load() == 0, "zero double drops in zero cap");
    assert(ID_MASK_DROPPED.load() == (((1 as u64) << 41) | ((1 as u64) << 42)), "cap 0 exact ids");
    (move z).destroy_empty();
}

fn test_linear_token_recovery_and_destroy_empty() {
    reset_tracking();
    var list = InlineList<LinearToken, 2>::new();
    match list.try_push_returning(LinearToken::new(10)) {
        ok() => {},
        err(e) => {
            assert(false, "linear push 10 failed");
            discard (move e).into_value().consume();
        },
    }
    match list.try_insert_returning(0, LinearToken::new(20)) {
        ok() => {},
        err(e) => {
            assert(false, "linear insert 20 failed");
            discard (move e).into_value().consume();
        },
    }
    assert(list.is_full(), "linear list full");
    match list.try_push_returning(LinearToken::new(30)) {
        ok() => assert(false, "linear full push must fail"),
        err(e) => {
            let id = (move e).into_value().consume();
            assert(id == 30, "recovered linear push id 30");
        },
    }
    match list.try_insert_returning(1, LinearToken::new(40)) {
        ok() => assert(false, "linear full insert must fail"),
        err(e) => {
            let id = (move e).into_value().consume();
            assert(id == 40, "recovered linear insert id 40");
        },
    }
    if let tok = list.pop() {
        assert((move tok).consume() == 10, "popped id 10");
    } else {
        assert(false, "expected token 10");
    }
    if let tok = list.pop() {
        assert((move tok).consume() == 20, "popped id 20");
    } else {
        assert(false, "expected token 20");
    }
    (move list).destroy_empty();
    assert(LINEAR_CONSUMED.load() == 4, "all 4 linear tokens consumed");
    assert(LINEAR_DOUBLE.load() == 0, "no double consume");
    let expected_mask = ((1 as u64) << 10) | ((1 as u64) << 20) | ((1 as u64) << 30) | ((1 as u64) << 40);
    assert(LINEAR_MASK.load() == expected_mask, "exact linear token ids consumed");
}

fn main() {
    test_compat_full_error();
    test_move_only_recovery();
    test_zero_cap_move_only();
    test_linear_token_recovery_and_destroy_empty();
}
"""


SMALL_LIST_SOURCE = r"""module main;

import std::atomic::Atomic;
import std::collection::small_list::SmallList;
import std::collection::small_list::SpillError;
import std::memory::alloc_ref::AllocRef;
import std::memory::core::AllocError;
import std::memory::core::Heap;
import std::memory::core as memory_core;
import std::memory::testing::Counting;
import std::memory::testing::Failing;
import std::sync::AtomicShared;

static DROP_COUNT: Atomic<u64> = Atomic::new(0);
static DROP_LOG: Atomic<u64> = Atomic::new(0);
static ID_MASK_DROPPED: Atomic<u64> = Atomic::new(0);
static ID_DOUBLE_DROP: Atomic<u64> = Atomic::new(0);
static LINEAR_CONSUMED: Atomic<u64> = Atomic::new(0);
static LINEAR_MASK: Atomic<u64> = Atomic::new(0);
static LINEAR_DOUBLE: Atomic<u64> = Atomic::new(0);

fn reset_tracking() {
    DROP_COUNT.store(0);
    DROP_LOG.store(0);
    ID_MASK_DROPPED.store(0);
    ID_DOUBLE_DROP.store(0);
    LINEAR_CONSUMED.store(0);
    LINEAR_MASK.store(0);
    LINEAR_DOUBLE.store(0);
}

struct MoveOnly {
    id: u64;
}

fn MoveOnly::new(id: u64): Self {
    return MoveOnly { id: id };
}

drop fn MoveOnly(self: &mut MoveOnly) {
    assert(self.id < 64, "MoveOnly id out of bitmask range");
    let bit = (1 as u64) << self.id;
    let prev = ID_MASK_DROPPED.fetch_or_explicit(bit, .relaxed);
    if ((prev & bit) != 0) {
        ID_DOUBLE_DROP.store(1);
    }
    let cur = DROP_LOG.load();
    DROP_LOG.store(cur *% 100 +% self.id);
    discard DROP_COUNT.fetch_add_wrapping(1);
}

linear struct LinearToken {
    id: u64;
}

fn LinearToken::new(id: u64): Self {
    return LinearToken { id: id };
}

move fn LinearToken.consume(): u64 {
    let out = self.id;
    assert(out < 64, "LinearToken id out of bitmask range");
    let bit = (1 as u64) << out;
    let prev = LINEAR_MASK.fetch_or_explicit(bit, .relaxed);
    if ((prev & bit) != 0) {
        LINEAR_DOUBLE.store(1);
    }
    discard LINEAR_CONSUMED.fetch_add_wrapping(1);
    var spent = memory_core::Uninit<LinearToken>::new();
    unsafe {
        spent.write(move self);
    }
    return out;
}

fn is_oom(e: AllocError): bool {
    return match e {
        .out_of_memory => true,
        _ => false,
    };
}

fn ptr_addr(p: const MoveOnly*): usize {
    unsafe {
        return memory_core::transmute<usize>(p);
    }
}

fn bounce_list(list: SmallList<MoveOnly, 4>, expected_ptr: usize): SmallList<MoveOnly, 4> {
    let cur_ptr = ptr_addr(list.as_slice().as_ptr());
    assert(cur_ptr == expected_ptr, "heap pointer changed across move-by-value call");
    return list;
}

fn test_inline_zero_alloc_spill_move_and_drop_order() {
    reset_tracking();
    let counter = AtomicShared::new(Counting::new(Heap {}));
    let alloc = AllocRef::shared(counter.clone());
    {
        var list = SmallList<MoveOnly, 4>::using(move alloc);
        var i: u64 = 1;
        while (i <= 4) {
            list.push(MoveOnly::new(i));
            i += 1;
        }
        assert(!list.is_spilled(), "must remain inline at N=4");
        assert(list.capacity() == 4, "capacity == 4 while inline");
        assert(counter.get().allocations() == 0, "zero allocations while inline");
        assert(counter.get().live_blocks() == 0, "zero live blocks while inline");
        assert(counter.get().live_bytes() == 0, "zero live bytes while inline");

        // Inline move before spill.
        var moved_inline = move list;
        assert(!moved_inline.is_spilled(), "still inline after move");
        assert(moved_inline.len() == 4, "len 4 after inline move");
        assert(moved_inline[0].id == 1 && moved_inline[3].id == 4, "inline values intact after move");

        // Spill at N+1.
        moved_inline.push(MoveOnly::new(5));
        assert(moved_inline.is_spilled(), "must spill at N+1");
        assert(moved_inline.capacity() > 4, "capacity > 4 after spill");
        assert(counter.get().allocations() == 1, "exactly one alloc on spill");
        assert(counter.get().live_blocks() == 1, "one live block after spill");

        let heap_addr = ptr_addr(moved_inline.as_slice().as_ptr());
        var moved_spilled = move moved_inline;
        assert(moved_spilled.is_spilled(), "still spilled after move");
        assert(ptr_addr(moved_spilled.as_slice().as_ptr()) == heap_addr, "heap pointer stable on local move");

        var bounced = bounce_list(move moved_spilled, heap_addr);
        assert(ptr_addr(bounced.as_slice().as_ptr()) == heap_addr, "heap pointer stable after return move");
        assert(bounced.len() == 5, "len 5 after move");
        assert(
            bounced[0].id == 1 && bounced[1].id == 2 && bounced[2].id == 3 && bounced[3].id == 4 && bounced[4].id == 5,
            "order intact"
        );
        assert(counter.get().live_blocks() == 1, "still one live block");
        assert(DROP_COUNT.load() == 0, "no drops before scope exit");
    }
    assert(counter.get().live_blocks() == 0, "zero live blocks after drop");
    assert(counter.get().live_bytes() == 0, "zero live bytes after drop");
    assert(DROP_COUNT.load() == 5, "exact drop count == 5");
    assert(ID_DOUBLE_DROP.load() == 0, "zero double drops");
    assert(DROP_LOG.load() == 102030405, "exact drop order [1,2,3,4,5]");
}

fn test_oom_during_spill_preserves_inline_and_returns_move_only() {
    reset_tracking();
    let failing = AtomicShared::new(Failing::new(Counting::new(Heap {}), 0));
    let alloc = AllocRef::shared(failing.clone());
    {
        var list = SmallList<MoveOnly, 4>::using(move alloc);
        list.push(MoveOnly::new(11));
        list.push(MoveOnly::new(12));
        list.push(MoveOnly::new(13));
        list.push(MoveOnly::new(14));
        assert(!list.is_spilled(), "inline before spill");
        assert(failing.get().requests() == 0, "no alloc request yet");

        match list.try_push_returning(MoveOnly::new(55)) {
            ok() => assert(false, "expected OOM on spill"),
            err(e) => {
                assert(is_oom(e.error), "expected out_of_memory");
                assert(e.value.id == 55, "recovered id == 55");
                assert(DROP_COUNT.load() == 0, "OOM must not drop value");
                assert(!list.is_spilled(), "list stays inline after OOM spill");
                assert(list.len() == 4, "list len unchanged");
                assert(
                    list[0].id == 11 && list[1].id == 12 && list[2].id == 13 && list[3].id == 14,
                    "inline elements untouched"
                );
                assert(failing.get().inner().live_blocks() == 0, "no leaked blocks on OOM spill");
            },
        }
        assert(DROP_COUNT.load() == 1, "recovered value dropped once");
        assert(ID_DOUBLE_DROP.load() == 0, "no double drop");
    }
    assert(failing.get().inner().live_blocks() == 0, "zero live blocks at end");
    assert(DROP_COUNT.load() == 5, "total drops == 5");
    assert(ID_DOUBLE_DROP.load() == 0, "zero double drops total");
    assert(DROP_LOG.load() == 5511121314, "drop order [55, 11, 12, 13, 14]");
}

fn test_oom_during_spill_linear_token() {
    reset_tracking();
    let failing = AtomicShared::new(Failing::new(Counting::new(Heap {}), 0));
    let alloc = AllocRef::shared(failing.clone());
    var list = SmallList<LinearToken, 2>::using(move alloc);
    match list.try_push_returning(LinearToken::new(1)) {
        ok() => {},
        err(e) => {
            assert(false, "inline push 1 failed");
            discard (move e).into_value().consume();
        },
    }
    match list.try_push_returning(LinearToken::new(2)) {
        ok() => {},
        err(e) => {
            assert(false, "inline push 2 failed");
            discard (move e).into_value().consume();
        },
    }
    match list.try_push_returning(LinearToken::new(3)) {
        ok() => assert(false, "expected OOM on linear spill"),
        err(e) => {
            assert(is_oom(e.error), "expected out_of_memory for linear spill");
            let id = (move e).into_value().consume();
            assert(id == 3, "recovered linear id == 3");
        },
    }
    assert(!list.is_spilled(), "linear list stayed inline");
    assert(list.len() == 2, "linear list len == 2");
    if let tok = list.pop() {
        assert((move tok).consume() == 2, "popped 2");
    } else {
        assert(false, "expected 2");
    }
    if let tok = list.pop() {
        assert((move tok).consume() == 1, "popped 1");
    } else {
        assert(false, "expected 1");
    }
    (move list).destroy_empty();
    assert(LINEAR_CONSUMED.load() == 3, "all 3 linear tokens consumed");
    assert(LINEAR_DOUBLE.load() == 0, "zero linear double consume");
    assert(LINEAR_MASK.load() == (((1 as u64) << 1) | ((1 as u64) << 2) | ((1 as u64) << 3)), "exact linear ids");
    assert(failing.get().inner().live_blocks() == 0, "zero live blocks");
}

fn test_oom_during_realloc_preserves_spilled_elements() {
    reset_tracking();
    let failing = AtomicShared::new(Failing::new(Counting::new(Heap {}), 1));
    let alloc = AllocRef::shared(failing.clone());
    {
        var list = SmallList<MoveOnly, 4>::using(move alloc);
        var i: u64 = 1;
        while (i <= 4) {
            list.push(MoveOnly::new(i));
            i += 1;
        }
        // Spill succeeds (request 0).
        list.push(MoveOnly::new(5));
        assert(list.is_spilled(), "spilled after 5th");
        let cap = list.capacity();
        while (list.len() < cap) {
            let next_id = (list.len() as u64) + 1;
            list.push(MoveOnly::new(next_id));
        }
        let prev_len = list.len();
        let prev_ptr = ptr_addr(list.as_slice().as_ptr());
        // Realloc fails (request 1).
        match list.try_push_returning(MoveOnly::new(60)) {
            ok() => assert(false, "expected OOM on realloc"),
            err(e) => {
                assert(is_oom(e.error), "expected OOM error");
                assert(e.value.id == 60, "recovered value 60");
                assert(DROP_COUNT.load() == 0, "no drop on realloc OOM");
                assert(list.len() == prev_len, "len unchanged on realloc OOM");
                assert(list.capacity() == cap, "capacity unchanged on realloc OOM");
                assert(ptr_addr(list.as_slice().as_ptr()) == prev_ptr, "old heap block retained");
                var j: usize = 0;
                while (j < prev_len) {
                    assert(list[j].id == (j as u64) + 1, "spilled element intact");
                    j += 1;
                }
                assert(failing.get().inner().live_blocks() == 1, "exactly one live heap block");
            },
        }
        assert(DROP_COUNT.load() == 1, "recovered 60 dropped once");
        assert(ID_DOUBLE_DROP.load() == 0, "no double drop");
    }
    assert(failing.get().inner().live_blocks() == 0, "zero live blocks after drop");
    assert(failing.get().inner().live_bytes() == 0, "zero live bytes after drop");
    assert(DROP_COUNT.load() == 9, "expected 1 + 8 drops");
    assert(ID_DOUBLE_DROP.load() == 0, "zero double drops total");
}

fn test_truncate_and_clear_drop_order() {
    reset_tracking();
    let counter = AtomicShared::new(Counting::new(Heap {}));
    let alloc = AllocRef::shared(counter.clone());
    {
        var list = SmallList<MoveOnly, 2>::using(move alloc);
        list.push(MoveOnly::new(10));
        list.push(MoveOnly::new(20));
        list.push(MoveOnly::new(30));
        list.push(MoveOnly::new(40));
        assert(list.is_spilled(), "spilled");
        list.truncate(2);
        assert(DROP_COUNT.load() == 2, "truncate dropped 2");
        assert(DROP_LOG.load() == 3040, "truncate dropped [30, 40]");
        list.clear();
        assert(DROP_COUNT.load() == 4, "clear dropped remaining 2");
        assert(DROP_LOG.load() == 30401020, "clear dropped [10, 20]");
        list.shrink_to_fit();
        assert(!list.is_spilled(), "back inline after shrink_to_fit");
        assert(counter.get().live_blocks() == 0, "heap freed by shrink_to_fit");
    }
    assert(DROP_COUNT.load() == 4, "no extra drops on scope exit");
    assert(counter.get().live_blocks() == 0, "no leaked blocks");
}

fn main() {
    test_inline_zero_alloc_spill_move_and_drop_order();
    test_oom_during_spill_preserves_inline_and_returns_move_only();
    test_oom_during_spill_linear_token();
    test_oom_during_realloc_preserves_spilled_elements();
    test_truncate_and_clear_drop_order();
}
"""


FIXED_BIT_SET_SOURCE = r"""module main;

import std::collection::fixed_bit_set::FixedBitSet;
import std::memory::core as memory_core;

fn eq_some(opt: usize?, expected: usize): bool {
    if let v = opt {
        return v == expected;
    }
    return false;
}

fn is_null(opt: usize?): bool {
    if let _v = opt {
        return false;
    }
    return true;
}

fn dirty_70(w0: u64, w1: u64): FixedBitSet<70> {
    let raw: u64[2] = [w0, w1];
    unsafe {
        return memory_core::transmute<FixedBitSet<70>>(raw);
    }
}

fn test_bits_0() {
    var bs = FixedBitSet<0>::new();
    assert(bs.count_ones() == 0, "b0 count");
    assert(is_null(bs.first_one()), "b0 first_one");
    assert(is_null(bs.last_one()), "b0 last_one");
    assert(is_null(bs.first_zero()), "b0 first_zero");
    assert(is_null(bs.last_zero()), "b0 last_zero");
    var other = FixedBitSet<0>::new();
    bs.union_with(&other);
    bs.intersect_with(&other);
    bs.difference_with(&other);
    bs.symmetric_difference_with(&other);
    assert(bs.is_empty(), "b0 still empty");
}

fn test_bits_1() {
    var a = FixedBitSet<1>::new();
    assert(a.count_ones() == 0, "b1 empty count");
    assert(eq_some(a.first_zero(), 0), "b1 empty first_zero");
    assert(eq_some(a.last_zero(), 0), "b1 empty last_zero");
    assert(is_null(a.first_one()), "b1 empty first_one");
    assert(is_null(a.last_one()), "b1 empty last_one");

    assert(a.insert(0), "b1 insert 0");
    assert(a.count_ones() == 1, "b1 full count");
    assert(eq_some(a.first_one(), 0), "b1 full first_one");
    assert(eq_some(a.last_one(), 0), "b1 full last_one");
    assert(is_null(a.first_zero()), "b1 full first_zero");
    assert(is_null(a.last_zero()), "b1 full last_zero");

    var empty = FixedBitSet<1>::new();
    var u = empty;
    u.union_with(&a);
    assert(u.contains(0) && u.count_ones() == 1, "b1 union");
    var inter = u;
    inter.intersect_with(&empty);
    assert(inter.is_empty() && eq_some(inter.first_zero(), 0), "b1 intersect");
    var diff = u;
    diff.difference_with(&a);
    assert(diff.is_empty(), "b1 diff");
    var sym = u;
    sym.symmetric_difference_with(&a);
    assert(sym.is_empty(), "b1 sym");
}

fn test_bits_64() {
    var bs = FixedBitSet<64>::new();
    assert(eq_some(bs.first_zero(), 0), "b64 empty first_zero");
    assert(eq_some(bs.last_zero(), 63), "b64 empty last_zero");

    bs.fill();
    assert(bs.count_ones() == 64, "b64 full count");
    assert(is_null(bs.first_zero()), "b64 full first_zero");
    assert(is_null(bs.last_zero()), "b64 full last_zero");
    assert(eq_some(bs.first_one(), 0), "b64 full first_one");
    assert(eq_some(bs.last_one(), 63), "b64 full last_one");

    assert(bs.remove(63), "b64 remove 63");
    assert(eq_some(bs.first_zero(), 63), "b64 first_zero 63");
    assert(eq_some(bs.last_zero(), 63), "b64 last_zero 63");

    assert(bs.remove(0), "b64 remove 0");
    assert(eq_some(bs.first_zero(), 0), "b64 first_zero 0");
    assert(eq_some(bs.last_zero(), 63), "b64 last_zero 63");

    var mask = FixedBitSet<64>::new();
    discard mask.insert(0);
    discard mask.insert(31);
    discard mask.insert(63);
    bs.union_with(&mask);
    assert(bs.count_ones() == 64, "b64 union restored full");
    bs.difference_with(&mask);
    assert(bs.count_ones() == 61, "b64 diff removed 3");
    assert(eq_some(bs.first_zero(), 0), "b64 diff first_zero 0");
    assert(eq_some(bs.last_zero(), 63), "b64 diff last_zero 63");
    bs.symmetric_difference_with(&mask);
    assert(bs.count_ones() == 64, "b64 sym restored full");
    bs.intersect_with(&mask);
    assert(bs.count_ones() == 3, "b64 intersect 3");
    assert(eq_some(bs.first_one(), 0) && eq_some(bs.last_one(), 63), "b64 intersect ends");
}

fn test_bits_70_and_padding_masking() {
    let tail_valid: u64 = 63; // 0x3F for bits 64..69
    var bs = FixedBitSet<70>::new();
    assert(eq_some(bs.first_zero(), 0), "b70 empty first_zero");
    assert(eq_some(bs.last_zero(), 69), "b70 empty last_zero");
    assert(is_null(bs.first_one()), "b70 empty first_one");
    assert(is_null(bs.last_one()), "b70 empty last_one");

    bs.fill();
    assert(bs.count_ones() == 70, "b70 full count");
    assert(bs.as_slice()[1] == tail_valid, "b70 fill masked tail");
    assert(is_null(bs.first_zero()), "b70 full first_zero");
    assert(is_null(bs.last_zero()), "b70 full last_zero");
    assert(eq_some(bs.first_one(), 0), "b70 full first_one");
    assert(eq_some(bs.last_one(), 69), "b70 full last_one");

    assert(bs.remove(69), "b70 remove 69");
    assert(eq_some(bs.first_zero(), 69), "b70 first_zero 69");
    assert(eq_some(bs.last_zero(), 69), "b70 last_zero 69");

    assert(bs.remove(64), "b70 remove 64");
    assert(eq_some(bs.first_zero(), 64), "b70 first_zero 64");
    assert(eq_some(bs.last_zero(), 69), "b70 last_zero 69");

    assert(bs.remove(5), "b70 remove 5");
    assert(eq_some(bs.first_zero(), 5), "b70 first_zero 5");
    assert(eq_some(bs.last_zero(), 69), "b70 last_zero 69");

    // Bitwise set ops across word boundary.
    var a = FixedBitSet<70>::new();
    discard a.insert(0);
    discard a.insert(5);
    discard a.insert(63);
    discard a.insert(64);
    discard a.insert(69);

    var b = FixedBitSet<70>::new();
    discard b.insert(5);
    discard b.insert(12);
    discard b.insert(64);
    discard b.insert(68);

    var u = a;
    u.union_with(&b);
    assert(u.count_ones() == 7, "b70 union count");
    assert(u.contains(0) && u.contains(5) && u.contains(12) && u.contains(63) && u.contains(64) && u.contains(68) && u.contains(69), "b70 union bits");

    var inter = a;
    inter.intersect_with(&b);
    assert(inter.count_ones() == 2, "b70 intersect count");
    assert(inter.contains(5) && inter.contains(64), "b70 intersect bits");

    var diff = a;
    diff.difference_with(&b);
    assert(diff.count_ones() == 3, "b70 diff count");
    assert(diff.contains(0) && diff.contains(63) && diff.contains(69), "b70 diff bits");

    var sym = a;
    sym.symmetric_difference_with(&b);
    assert(sym.count_ones() == 5, "b70 sym count");
    assert(sym.contains(0) && sym.contains(12) && sym.contains(63) && sym.contains(68) && sym.contains(69), "b70 sym bits");

    // Corrupt padding bits >= 70 directly and verify queries/ops never observe them.
    let all_ones: u64 = 18446744073709551615;
    let dirty_high_only = dirty_70(0, all_ones & ~tail_valid);
    assert(dirty_high_only.count_ones() == 0, "dirty padding must not affect count_ones");
    assert(is_null(dirty_high_only.first_one()), "dirty padding must not affect first_one");
    assert(is_null(dirty_high_only.last_one()), "dirty padding must not affect last_one");
    assert(eq_some(dirty_high_only.first_zero(), 0), "dirty padding must not affect first_zero");
    assert(eq_some(dirty_high_only.last_zero(), 69), "dirty padding must not affect last_zero");

    let dirty_word1_full = dirty_70(0, all_ones);
    assert(dirty_word1_full.count_ones() == 6, "dirty word1 count == 6");
    assert(eq_some(dirty_word1_full.first_one(), 64), "dirty word1 first_one == 64");
    assert(eq_some(dirty_word1_full.last_one(), 69), "dirty word1 last_one == 69");
    assert(eq_some(dirty_word1_full.first_zero(), 0), "dirty word1 first_zero == 0");
    assert(eq_some(dirty_word1_full.last_zero(), 63), "dirty word1 last_zero == 63");

    let dirty_all_full = dirty_70(all_ones, all_ones);
    assert(dirty_all_full.count_ones() == 70, "dirty all full count == 70");
    assert(is_null(dirty_all_full.first_zero()), "dirty all full first_zero == null");
    assert(is_null(dirty_all_full.last_zero()), "dirty all full last_zero == null");

    // Bitwise ops scrub dirty padding bits.
    var scrub_u = dirty_70(1, all_ones);
    scrub_u.union_with(&dirty_70(2, all_ones & ~tail_valid));
    assert((scrub_u.as_slice()[1] & ~tail_valid) == 0, "union_with scrubs tail bits");
    assert(scrub_u.count_ones() == 8, "union_with scrubbed count");

    var scrub_i = dirty_70(3, all_ones);
    scrub_i.intersect_with(&dirty_70(1, all_ones));
    assert((scrub_i.as_slice()[1] & ~tail_valid) == 0, "intersect_with scrubs tail bits");
    assert(scrub_i.count_ones() == 7, "intersect_with scrubbed count");

    var scrub_d = dirty_70(3, all_ones);
    scrub_d.difference_with(&dirty_70(1, 0));
    assert((scrub_d.as_slice()[1] & ~tail_valid) == 0, "difference_with scrubs tail bits");
    assert(scrub_d.count_ones() == 7, "difference_with scrubbed count");

    var scrub_s = dirty_70(3, all_ones);
    scrub_s.symmetric_difference_with(&dirty_70(1, 0));
    assert((scrub_s.as_slice()[1] & ~tail_valid) == 0, "symmetric_difference_with scrubs tail bits");
    assert(scrub_s.count_ones() == 7, "symmetric_difference_with scrubbed count");
}

fn main() {
    test_bits_0();
    test_bits_1();
    test_bits_64();
    test_bits_70_and_padding_masking();
}
"""


class M4S14CollectionsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="m4-s14-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
        )
        self.env.pop("CRUX_DAEMON", None)

    def build_and_run(self, name: str, source: str):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = subprocess.run(
            [
                str(COMPILER),
                "build",
                str(src),
                "-o",
                str(exe),
                "--cache-root",
                str(self.root / "cache"),
            ],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=180,
        )
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run(
            [str(exe)],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(run.returncode, 0, (name, run.stdout, run.stderr))

    def test_inline_list_retaining_insertion(self):
        self.build_and_run("inline_list", INLINE_LIST_SOURCE)

    def test_small_list_spill_move_drop_oom(self):
        self.build_and_run("small_list", SMALL_LIST_SOURCE)

    def test_fixed_bit_set_ops_and_zero_finders(self):
        self.build_and_run("fixed_bit_set", FIXED_BIT_SET_SOURCE)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
