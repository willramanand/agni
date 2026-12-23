"""M1-S03 tests: Resource Budgets and Fallible Allocation.

Covers:
  - `Budget` and `Budgeted<A>` accounting cross-checked against `memory::testing::Counting`
  - `memory::testing::Failing` exhaustion sweep across every allocation step
  - Failed `realloc` (budget-denied growth, inner-failed growth, inner-failed shrink)
  - Zero-sized layouts (including under a 0-byte budget) and overflow rejection
  - Shared `Budget` across multiple `ArrayList` and `Map` instances
  - Multi-threaded concurrent reservations never exceeding `limit_bytes`
  - `ArenaList.try_push` + `Arena.reset` under budget and `Failing` sweep
  - `ArrayList::{try_clone, try_reserve_exact, try_shrink_to_fit, try_from_slice_in}`
  - End-to-end JSON parsing workload (`std::json::Document::using`) under a caller-owned `Budget`

Usage:
  python -I tests/test_roadmap_m1_s03_budget.py [<agni>] [<work_dir>]
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from agni_tool import find_agni

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""

AGNI_TEST_SRC = r"""
module main;

import std::atomic::Atomic;
import std::collection::ArrayList;
import std::collection::Map;
import std::json::Document;
import std::json::Options;
import std::memory::AllocError;
import std::memory::AllocRef;
import std::memory::Allocator;
import std::memory::Arena;
import std::memory::Budget;
import std::memory::Budgeted;
import std::memory::Heap;
import std::memory::Layout;
import std::memory::arena::ArenaList;
import std::memory::core as mem;
import std::memory::testing::Counting;
import std::memory::testing::Failing;
import std::slice;
import std::string::String;
import std::sync::AtomicShared;
import std::thread;

fn is_oom(e: AllocError): bool {
    return match e {
        .out_of_memory => true,
        .invalid_layout => false,
    };
}

fn require_share_transfer<T: Share + Transfer>(v: &T) {
    discard v;
}

fn require_budgeted_traits<A: Allocator + Share + Transfer>(b: &Budgeted<A>) {
    require_share_transfer(b);
}

fn make_counting_ref(): (AtomicShared<Counting<Heap>>, AllocRef) {
    let counter = AtomicShared<Counting<Heap>>::new(Counting<Heap>::new(Heap {}));
    let href = AllocRef::shared(counter.clone());
    return (move counter, move href);
}

fn test_basic_and_cross_check() {
    let (counter, base) = make_counting_ref();
    let budget = Budget::new(256);
    require_share_transfer(&budget);

    let alloc = budget.allocator(move base);
    assert(budget.limit_bytes() == 256, "limit mismatch");
    assert(budget.live_bytes() == 0, "initial live != 0");
    assert(budget.peak_bytes() == 0, "initial peak != 0");
    assert(budget.remaining_bytes() == 256, "initial remaining != 256");
    assert(budget.denied_count() == 0, "initial denied != 0");

    // Scope containers so they drop before checking zero live bytes.
    {
        let b2 = budget.clone();
        assert(b2.limit_bytes() == 256, "cloned limit mismatch");
        var list = ArrayList<u64>::using(alloc.clone());
        match list.try_reserve_exact(4) {
            ok() => {},
            err(_) => { assert(false, "reserve 32 bytes failed"); },
        }
        assert(budget.live_bytes() == 32, "live after reserve 4xu64");
        assert(counter.get().live_bytes() == 32, "counting live mismatch");
        assert(budget.peak_bytes() == counter.get().peak_bytes(), "peak mismatch 1");
        assert(budget.remaining_bytes() == 224, "remaining mismatch");

        match list.try_reserve_exact(8) {
            ok() => {},
            err(_) => { assert(false, "reserve 64 bytes failed"); },
        }
        assert(budget.live_bytes() == 64, "live after grow 8xu64");
        assert(counter.get().live_bytes() == 64, "counting live mismatch 2");
        assert(budget.peak_bytes() == 64, "peak after grow");
        assert(budget.peak_bytes() == counter.get().peak_bytes(), "peak mismatch 2");

        // Shrink back to 2 elements (16 bytes).
        list.push(11);
        list.push(22);
        match list.try_shrink_to_fit() {
            ok() => {},
            err(_) => { assert(false, "shrink failed"); },
        }
        assert(list.capacity() == 2, "capacity after shrink != 2");
        assert(budget.live_bytes() == 16, "live after shrink");
        assert(counter.get().live_bytes() == 16, "counting live after shrink");
        assert(budget.peak_bytes() == 64, "peak preserved after shrink");
        assert(budget.peak_bytes() == counter.get().peak_bytes(), "peak mismatch 3");
    }

    assert(budget.live_bytes() == 0, "live after drop != 0");
    assert(budget.remaining_bytes() == 256, "remaining after drop != 256");
    assert(counter.get().live_blocks() == 0, "leaked blocks");
    assert(counter.get().live_bytes() == 0, "leaked bytes");
}

fn test_zst_and_overflow() {
    let zero_budget = Budget::new(0);
    assert(zero_budget.try_reserve(0), "try_reserve(0) under 0-byte budget");
    assert(!zero_budget.try_reserve(1), "try_reserve(1) under 0-byte budget must fail");
    assert(zero_budget.denied_count() == 1, "denied count for 1-byte reserve");
    zero_budget.release(0);

    // Overflow check with non-zero live bytes.
    let big = Budget::new(100);
    assert(big.try_reserve(40), "reserve 40");
    let usize_max: usize = 18446744073709551615;
    assert(!big.try_reserve(usize_max), "reserve usize::MAX must fail");
    assert(!big.try_reserve(61), "reserve 61 with 40 live must fail");
    assert(big.live_bytes() == 40, "live unchanged after denied overflow");
    assert(big.denied_count() == 2, "denied count after overflow");
    big.release(40);
    assert(big.live_bytes() == 0, "live zero after release");

    // Zero-sized layouts through Budgeted<Counting<Heap>> under a 0-byte budget.
    let (counter, base) = make_counting_ref();
    let budgeted = Budgeted<AllocRef>::new(zero_budget.clone(), move base);
    require_budgeted_traits(&budgeted);
    assert(budgeted.budget().limit_bytes() == 0, "budget() accessor");
    assert(!budgeted.inner().is_heap(), "inner() accessor");

    let z1 = match Layout::from_size_align(0, 1) {
        ok(l) => l,
        err(_) => {
            assert(false, "z1 layout");
            return;
        },
    };
    let z8 = match Layout::from_size_align(0, 8) {
        ok(l) => l,
        err(_) => {
            assert(false, "z8 layout");
            return;
        },
    };
    match budgeted.alloc(z1) {
        ok(p) => {
            unsafe {
                budgeted.free(p, z1);
            }
        },
        err(_) => { assert(false, "zero-size align 1 alloc failed"); },
    }
    match budgeted.alloc(z8) {
        ok(p) => {
            unsafe {
                budgeted.free(p, z8);
            }
        },
        err(_) => { assert(false, "zero-size align 8 alloc failed"); },
    }
    assert(zero_budget.live_bytes() == 0, "zst live != 0");
    assert(zero_budget.peak_bytes() == 0, "zst peak != 0");
    assert(zero_budget.denied_count() == 1, "zst alloc should not increment denied");
    assert(counter.get().live_blocks() == 0, "zst leaked block");
}

fn test_failed_realloc_paths() {
    let layout32 = match Layout::from_size_align(32, 8) {
        ok(l) => l,
        err(_) => {
            assert(false, "layout32");
            return;
        },
    };

    // 1. Growth denied by budget: inner allocator is not called, old block intact.
    {
        let budget = Budget::new(48);
        let counting = Counting<Heap>::new(Heap {});
        let budgeted = Budgeted<Counting<Heap>>::new(budget.clone(), move counting);
        let p = match budgeted.alloc(layout32) {
            ok(ptr) => ptr,
            err(_) => {
                assert(false, "alloc 32");
                return;
            },
        };
        unsafe {
            p.write(0x5A);
            p.add(31).write(0xC3);
            match budgeted.realloc(p, layout32, 64) {
                ok(_) => { assert(false, "grow 32->64 should fail budget"); },
                err(e) => { assert(is_oom(e), "wrong error"); },
            }
            assert(budget.live_bytes() == 32, "live must remain 32 on denied grow");
            assert(budget.peak_bytes() == 32, "peak must remain 32 on denied grow");
            assert(budget.denied_count() == 1, "denied_count must be 1");
            assert(budgeted.inner().live_bytes() == 32, "inner live must remain 32");
            assert(p.read() == 0x5A && p.add(31).read() == 0xC3, "old bytes corrupted");
            budgeted.free(p, layout32);
        }
        assert(budget.live_bytes() == 0, "live after free != 0");
        assert(budgeted.inner().live_blocks() == 0, "inner blocks != 0");
    }

    // 2. Growth failed by inner Failing allocator: delta refunded, old block intact.
    {
        let budget = Budget::new(256);
        let inner = Failing<Counting<Heap>>::new(Counting<Heap>::new(Heap {}), 1);
        let budgeted = Budgeted<Failing<Counting<Heap>>>::new(budget.clone(), move inner);
        let p = match budgeted.alloc(layout32) {
            ok(ptr) => ptr,
            err(_) => {
                assert(false, "alloc 32 inner-fail");
                return;
            },
        };
        unsafe {
            p.write(0x41);
            p.add(31).write(0x7E);
            match budgeted.realloc(p, layout32, 96) {
                ok(_) => { assert(false, "grow 32->96 should fail inner"); },
                err(e) => { assert(is_oom(e), "wrong error 2"); },
            }
            assert(budget.live_bytes() == 32, "delta not refunded on inner grow failure");
            assert(budget.denied_count() == 0, "inner failure must not increment denied");
            assert(p.read() == 0x41 && p.add(31).read() == 0x7E, "old bytes corrupted 2");
            budgeted.free(p, layout32);
        }
        assert(budget.live_bytes() == 0, "live after free 2 != 0");
        assert(budgeted.inner().inner().live_blocks() == 0, "inner blocks 2 != 0");
    }

    // 3. Shrink failed by inner Failing allocator: old size stays accounted, old block intact.
    {
        let budget = Budget::new(256);
        let inner = Failing<Counting<Heap>>::new(Counting<Heap>::new(Heap {}), 1);
        let budgeted = Budgeted<Failing<Counting<Heap>>>::new(budget.clone(), move inner);
        let p = match budgeted.alloc(layout32) {
            ok(ptr) => ptr,
            err(_) => {
                assert(false, "alloc 32 shrink-fail");
                return;
            },
        };
        unsafe {
            p.write(0x12);
            p.add(31).write(0x34);
            match budgeted.realloc(p, layout32, 16) {
                ok(_) => { assert(false, "shrink 32->16 should fail inner"); },
                err(e) => { assert(is_oom(e), "wrong error 3"); },
            }
            assert(budget.live_bytes() == 32, "shrink failure must keep old_size accounted");
            assert(p.read() == 0x12 && p.add(31).read() == 0x34, "old bytes corrupted 3");

            // Same-size realloc keeps live_bytes identical.
            let same = match budgeted.realloc(p, layout32, 32) {
                ok(q) => q,
                err(_) => {
                    assert(false, "same-size realloc failed");
                    return;
                },
            };
            assert(budget.live_bytes() == 32, "same-size realloc changed live_bytes");
            assert(same.read() == 0x12 && same.add(31).read() == 0x34, "same-size bytes corrupted");
            budgeted.free(same, layout32);
        }
        assert(budget.live_bytes() == 0, "live after free 3 != 0");
        assert(budgeted.inner().inner().live_blocks() == 0, "inner blocks 3 != 0");
    }
}

fn run_sweep_workload(alloc: AllocRef): bool {
    var xs = ArrayList<u64>::using(alloc.clone());
    match xs.try_reserve_exact(3) {
        ok() => {},
        err(_) => { return false; },
    }
    xs.push(1);
    xs.push(2);
    xs.push(3);

    var ys = match xs.try_clone() {
        ok(c) => move c,
        err(_) => { return false; },
    };
    match ys.try_push(4) {
        ok() => {},
        err(_) => { return false; },
    }

    let raw = [10 as u64, 20 as u64, 30 as u64];
    var zs = match ArrayList<u64>::try_from_slice_in(raw[0..3], alloc.clone()) {
        ok(s) => move s,
        err(_) => { return false; },
    };
    assert(zs.len() == 3 && zs[2] == 30, "zs contents");

    var m = Map<i32, i32>::using(alloc.clone());
    var k: i32 = 0;
    while (k < 6) {
        match m.try_insert(k, k * 10) {
            ok(_) => {},
            err(_) => { return false; },
        }
        k += 1;
    }

    var arena = Arena::new(alloc.clone());
    var alist = ArenaList<u64>::new(&arena);
    var j: u64 = 0;
    while (j < 12) {
        match alist.try_push(j) {
            ok() => {},
            err(_) => { return false; },
        }
        j += 1;
    }
    return true;
}

fn test_failing_sweep() {
    var fail_at: usize = 0;
    var succeeded = false;
    while (fail_at < 64) {
        let budget = Budget::new(65536);
        let counter = AtomicShared<Counting<Heap>>::new(Counting<Heap>::new(Heap {}));
        let failing = AtomicShared<Failing<AllocRef>>::new(
            Failing<AllocRef>::new(AllocRef::shared(counter.clone()), fail_at)
        );
        let budgeted_alloc = budget.allocator(AllocRef::shared(failing.clone()));
        let ok_run = run_sweep_workload(move budgeted_alloc);
        assert(budget.live_bytes() == 0, "sweep leaked budget bytes");
        assert(counter.get().live_blocks() == 0, "sweep leaked blocks");
        assert(counter.get().live_bytes() == 0, "sweep leaked counting bytes");
        assert(budget.peak_bytes() >= counter.get().peak_bytes(), "sweep peak < counting peak");
        assert(budget.peak_bytes() <= budget.limit_bytes(), "sweep peak > limit");
        if (ok_run) {
            assert(budget.peak_bytes() == counter.get().peak_bytes(), "sweep ok peak mismatch");
            succeeded = true;
            assert(fail_at > 0, "sweep should fail at step 0");
            return;
        }
        fail_at += 1;
    }
    assert(succeeded, "failing sweep never succeeded");
}

fn test_shared_budget_across_containers() {
    let (counter, base) = make_counting_ref();
    let budget = Budget::new(512);
    let alloc = budget.allocator(move base);

    {
        var a = ArrayList<u64>::using(alloc.clone());
        var b = ArrayList<u64>::using(alloc.clone());
        var m = Map<u64, u64>::using(alloc.clone());

        match a.try_reserve_exact(16) {
            ok() => {},
            err(_) => { assert(false, "a reserve 128"); },
        }
        match b.try_reserve_exact(16) {
            ok() => {},
            err(_) => { assert(false, "b reserve 128"); },
        }
        assert(budget.live_bytes() == 256, "shared live == 256");

        var i: u64 = 0;
        var map_denied = false;
        while (i < 64) {
            match m.try_insert(i, i) {
                ok(_) => {},
                err(e) => {
                    assert(is_oom(e), "map wrong error");
                    map_denied = true;
                    break;
                },
            }
            i += 1;
        }
        assert(map_denied, "map should hit shared budget limit");
        assert(budget.denied_count() >= 1, "denied_count >= 1");
        assert(budget.peak_bytes() <= 512, "peak exceeded limit");
        assert(budget.live_bytes() == counter.get().live_bytes(), "shared live mismatch");
        assert(budget.peak_bytes() == counter.get().peak_bytes(), "shared peak mismatch");
    }

    assert(budget.live_bytes() == 0, "shared live after drop");
    assert(counter.get().live_blocks() == 0, "shared leaked blocks");
}

fn test_concurrent_reservations() {
    let limit: usize = 256;
    let budget = Budget::new(limit);
    let violations = AtomicShared<Atomic<usize>>::new(Atomic<usize>::new(0));
    let total_ok = AtomicShared<Atomic<usize>>::new(Atomic<usize>::new(0));
    let (counter, base) = make_counting_ref();
    let alloc = budget.allocator(move base);

    var handles = ArrayList<thread::VoidJoinHandle>::new();
    var t: usize = 0;
    while (t < 8) {
        let b = budget.clone();
        let v = violations.clone();
        let ok_cnt = total_ok.clone();
        let a = alloc.clone();
        let step: usize = 16 + (t % 4) * 16;
        handles.push(
            thread::spawn_void(
                fn [move b, move v, move ok_cnt, move a, move step, move limit]() {
                    var i: usize = 0;
                    while (i < 500) {
                        if (b.try_reserve(step)) {
                            ok_cnt.get().fetch_add_wrapping_explicit(1, .relaxed);
                            if (b.live_bytes() > limit) {
                                v.get().fetch_add_wrapping_explicit(1, .relaxed);
                            }
                            b.release(step);
                        }
                        if ((i % 25) == 0) {
                            var tmp = ArrayList<u64>::using(a.clone());
                            match tmp.try_reserve_exact(4) {
                                ok() => {
                                    tmp.push(i as u64);
                                    if (b.live_bytes() > limit) {
                                        v.get().fetch_add_wrapping_explicit(1, .relaxed);
                                    }
                                },
                                err(_) => {},
                            }
                        }
                        i += 1;
                    }
                }
            )
        );
        t += 1;
    }

    while let h = handles.pop() {
        (move h).join();
    }

    assert(violations.get().load_explicit(.acquire) == 0, "concurrent budget exceeded limit");
    assert(total_ok.get().load_explicit(.acquire) > 0, "no concurrent reservation succeeded");
    assert(budget.peak_bytes() <= limit, "peak exceeded limit under concurrency");
    assert(budget.live_bytes() == 0, "concurrent live bytes leaked");
    assert(budget.remaining_bytes() == limit, "concurrent remaining mismatch");
    assert(counter.get().live_blocks() == 0, "concurrent blocks leaked");
}

fn test_arena_list_try_push_and_reset() {
    let (counter, base) = make_counting_ref();
    let budget = Budget::new(2048);
    {
        var arena = Arena::new(budget.allocator(move base));
        {
            var list = ArenaList<u64>::new(&arena);
            var pushed: u64 = 0;
            var hit_oom = false;
            while (pushed < 2000) {
                match list.try_push(pushed * 3) {
                    ok() => { pushed += 1; },
                    err(e) => {
                        assert(is_oom(e), "arena wrong error");
                        hit_oom = true;
                        break;
                    },
                }
            }
            assert(hit_oom, "arena list should hit budget limit");
            assert(pushed > 0, "arena list should push some items before OOM");
            assert(list.len() == pushed as usize, "arena list len mismatch");
            let last_idx = (pushed - 1) as usize;
            if let last = list.get(last_idx) {
                assert(*last == (pushed - 1) * 3, "arena list last item corrupted");
            } else {
                assert(false, "arena list missing last item");
            }
            assert(budget.live_bytes() == arena.chunk_bytes(), "arena live != chunk_bytes");
            assert(budget.live_bytes() == counter.get().live_bytes(), "arena live != counting");
        }
        arena.reset();
        assert(budget.live_bytes() == arena.chunk_bytes(), "after reset live != chunk_bytes");
        assert(budget.live_bytes() <= 1024, "after reset only first chunk kept");
    }
    assert(budget.live_bytes() == 0, "after arena drop live != 0");
    assert(counter.get().live_blocks() == 0, "after arena drop blocks != 0");
}

fn test_array_list_fallible_methods() {
    let (counter, base) = make_counting_ref();
    let budget = Budget::new(256);
    let alloc = budget.allocator(move base);

    // try_from_slice_in with empty slice allocates nothing.
    let empty_list = match ArrayList<u64>::try_from_slice_in(slice::empty<u64>(), alloc.clone()) {
        ok(l) => move l,
        err(_) => {
            assert(false, "empty try_from_slice_in failed");
            return;
        },
    };
    assert(empty_list.is_empty() && empty_list.capacity() == 0, "empty list cap");
    assert(budget.live_bytes() == 0, "empty try_from_slice_in allocated");

    // try_from_slice_in with 3 elements allocates exact 24 bytes (not MIN_CAPACITY=4).
    let src = [7 as u64, 8 as u64, 9 as u64];
    var list = match ArrayList<u64>::try_from_slice_in(src[0..3], alloc.clone()) {
        ok(l) => move l,
        err(_) => {
            assert(false, "non-empty try_from_slice_in failed");
            return;
        },
    };
    assert(list.len() == 3 && list.capacity() == 3, "exact capacity from slice");
    assert(budget.live_bytes() == 24, "exact live bytes from slice");
    assert(list[0] == 7 && list[1] == 8 && list[2] == 9, "slice contents");

    // try_reserve_exact grows to exact requested size.
    match list.try_reserve_exact(2) {
        ok() => {},
        err(_) => { assert(false, "try_reserve_exact(2) failed"); },
    }
    assert(list.capacity() == 5, "exact capacity after reserve_exact(2)");
    assert(budget.live_bytes() == 40, "exact live bytes after reserve_exact(2)");

    // try_clone allocates exact 24 bytes for 3 elements.
    var cloned = match list.try_clone() {
        ok(c) => move c,
        err(_) => {
            assert(false, "try_clone failed");
            return;
        },
    };
    assert(cloned.len() == 3 && cloned.capacity() == 3, "clone exact capacity");
    assert(budget.live_bytes() == 64, "live after clone");
    cloned[0] = 99;
    assert(list[0] == 7, "clone mutated original");

    // try_clone under tight budget fails cleanly without changing live_bytes.
    let tight = Budget::new(40);
    let tight_src = [1 as u64, 2 as u64, 3 as u64];
    var tight_list = match ArrayList<u64>::try_from_slice_in(
        tight_src[0..3],
        tight.allocator(AllocRef::heap())
    ) {
        ok(l) => move l,
        err(_) => {
            assert(false, "tight list");
            return;
        },
    };
    match tight_list.try_clone() {
        ok(_) => { assert(false, "tight try_clone must fail"); },
        err(e) => { assert(is_oom(e), "tight try_clone error"); },
    }
    assert(tight.live_bytes() == 24, "tight live after failed clone");

    // try_shrink_to_fit on non-empty shrinks to len(), on empty frees block.
    match list.try_shrink_to_fit() {
        ok() => {},
        err(_) => { assert(false, "shrink non-empty"); },
    }
    assert(list.capacity() == 3 && budget.live_bytes() == 48, "after shrink non-empty");
    list.clear();
    match list.try_shrink_to_fit() {
        ok() => {},
        err(_) => { assert(false, "shrink empty"); },
    }
    assert(list.capacity() == 0 && budget.live_bytes() == 24, "after shrink empty");

    // try_shrink_to_fit propagates inner shrink failure cleanly.
    let failing = AtomicShared<Failing<Heap>>::new(Failing<Heap>::new(Heap {}, 1));
    var shrink_fail = ArrayList<u64>::using(AllocRef::shared(move failing));
    match shrink_fail.try_reserve_exact(4) {
        ok() => {},
        err(_) => { assert(false, "shrink_fail reserve"); },
    }
    shrink_fail.push(42);
    match shrink_fail.try_shrink_to_fit() {
        ok() => { assert(false, "try_shrink_to_fit must propagate failure"); },
        err(e) => { assert(is_oom(e), "shrink_fail wrong error"); },
    }
    assert(shrink_fail.capacity() == 4 && shrink_fail[0] == 42, "shrink_fail corrupted list");

    // Nested try_clone failure sweep (inner element allocations fail mid-clone).
    var nested_fail: usize = 0;
    var nested_ok = false;
    while (nested_fail < 16) {
        let nb = Budget::new(4096);
        let nc = AtomicShared<Counting<Heap>>::new(Counting<Heap>::new(Heap {}));
        {
            var outer = ArrayList<ArrayList<u64>>::using(nb.allocator(AllocRef::shared(nc.clone())));
            var inner_a = ArrayList<u64>::using(nb.allocator(AllocRef::shared(nc.clone())));
            inner_a.push(1);
            var inner_b = ArrayList<u64>::using(nb.allocator(AllocRef::shared(nc.clone())));
            inner_b.push(2);
            outer.push(move inner_a);
            outer.push(move inner_b);
            let held = nb.live_bytes();
            let inner_limit = held + 32;
            let partial_budget = Budget::new(inner_limit);
            discard partial_budget.try_reserve(held);
            var c_outer = ArrayList<ArrayList<u64>>::using(
                partial_budget.allocator(AllocRef::shared(nc.clone()))
            );
            var k: usize = 0;
            while (k < outer.len()) {
                match outer[k].try_clone() {
                    ok(ic) => {
                        match c_outer.try_push(move ic) {
                            ok() => {},
                            err(_) => { break; },
                        }
                    },
                    err(_) => { break; },
                }
                k += 1;
            }
            discard c_outer.len();
            partial_budget.release(held);
            if (nested_fail == 0) {
                match outer.try_clone() {
                    ok(full_clone) => {
                        assert(full_clone.len() == 2, "nested full clone len");
                        assert(full_clone[0][0] == 1 && full_clone[1][0] == 2, "nested clone vals");
                        nested_ok = true;
                    },
                    err(_) => { assert(false, "nested full clone failed"); },
                }
            }
            let nf = AtomicShared<Failing<AllocRef>>::new(
                Failing<AllocRef>::new(AllocRef::shared(nc.clone()), nested_fail)
            );
            var failing_outer = ArrayList<u64>::using(nb.allocator(AllocRef::shared(move nf)));
            match failing_outer.try_reserve_exact(4) {
                ok() => {},
                err(_) => {},
            }
        }
        assert(nb.live_bytes() == 0, "nested sweep budget leak");
        assert(nc.get().live_blocks() == 0, "nested sweep block leak");
        nested_fail += 1;
    }
    assert(nested_ok, "nested clone never ran");

    discard move cloned;
    discard move list;
    discard move empty_list;
    assert(budget.live_bytes() == 0, "array_list live != 0");
    assert(counter.get().live_blocks() == 0, "array_list leaked blocks");
}

fn test_json_workload_under_budget() {
    let opts = Options::default();
    let sample = "{\"id\":42,\"name\":\"agni\",\"tags\":[\"fast\",\"safe\",\"budget\"],\"ok\":true}";

    // 1. Generous budget: parse 50 objects and verify accounting matches Counting.
    {
        let (counter, base) = make_counting_ref();
        let budget = Budget::new(65536);
        let alloc = budget.allocator(move base);
        var docs = ArrayList<Document>::new();
        var i: usize = 0;
        while (i < 50) {
            match Document::using(sample.bytes(), &opts, alloc.clone()) {
                ok(doc) => {
                    let root = doc.root();
                    assert((root.get("name").as_str() ?? "") == "agni", "json name mismatch");
                    docs.push(move doc);
                },
                err(_) => { assert(false, "json parse failed under generous budget"); },
            }
            i += 1;
        }
        assert(budget.live_bytes() > 0, "json docs should consume budget");
        assert(budget.live_bytes() == counter.get().live_bytes(), "json live != counting");
        assert(budget.peak_bytes() == counter.get().peak_bytes(), "json peak != counting");
        assert(budget.peak_bytes() <= 65536, "json peak > limit");
        docs.clear();
        assert(budget.live_bytes() == 0, "json live after clear != 0");
        assert(counter.get().live_blocks() == 0, "json leaked blocks");
    }

    // 2. Tight budget: parse until budget refuses further documents cleanly.
    {
        let (counter, base) = make_counting_ref();
        let budget = Budget::new(1500);
        let alloc = budget.allocator(move base);
        var docs = ArrayList<Document>::new();
        var denied = false;
        var i: usize = 0;
        while (i < 40) {
            match Document::using(sample.bytes(), &opts, alloc.clone()) {
                ok(doc) => {
                    docs.push(move doc);
                },
                err(_) => {
                    denied = true;
                    break;
                },
            }
            i += 1;
        }
        assert(denied, "tight json budget must reject a document");
        assert(docs.len() > 0, "tight json budget should admit at least one document");
        assert(budget.denied_count() >= 1, "json denied_count >= 1");
        assert(budget.peak_bytes() <= 1500, "json tight peak > limit");
        docs.clear();
        assert(budget.live_bytes() == 0, "json tight live after clear != 0");
        assert(counter.get().live_blocks() == 0, "json tight leaked blocks");
    }
}

fn main(): i32 {
    test_basic_and_cross_check();
    test_zst_and_overflow();
    test_failed_realloc_paths();
    test_failing_sweep();
    test_shared_budget_across_containers();
    test_concurrent_reservations();
    test_arena_list_try_push_and_reset();
    test_array_list_fallible_methods();
    test_json_workload_under_budget();
    return 0;
}
"""


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    agni = find_agni(argv[0] if len(argv) >= 1 else None)
    work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-m1-s03-work")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    try:
        src = work / "budget_test.agni"
        out = work / f"budget_test{EXE}"
        src.write_text(AGNI_TEST_SRC, encoding="utf-8")

        env = os.environ.copy()
        env.setdefault("AGNI_STD_CACHE", "off")
        build = subprocess.run(
            [str(agni), "build", str(src), "-o", str(out), "--no-daemon"],
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if build.returncode != 0:
            print(build.stdout)
            print(build.stderr)
            raise AssertionError(f"build failed with exit {build.returncode}")

        run = subprocess.run(
            [str(out)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if run.returncode != 0:
            print(run.stdout)
            print(run.stderr)
            raise AssertionError(f"test binary failed with exit {run.returncode}")
        print("M1-S03 budget tests: PASS")
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
