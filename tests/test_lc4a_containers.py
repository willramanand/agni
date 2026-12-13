"""LC4a audit tests: unsafe generic containers, erased owners, cross-thread handoffs, and drop counts."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class Lc4aAuditTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="lc4a-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            CLYNX_DAEMON="off",
            CLYNX_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args, **env):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env={**self.env, **env},
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_ok(self, source):
        path = self.root / "main.cx"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--format", "json", "--diagnostics-version", "1.2")
        self.assertEqual(res.returncode, 0, (source, res.stdout, res.stderr))

    def check_reject(self, source, code, needle=""):
        path = self.root / "main.cx"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--format", "json", "--diagnostics-version", "1.2")
        self.assertNotEqual(res.returncode, 0, ("expected reject", source, res.stdout))
        report = json.loads(res.stdout)
        errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(errors, report)
        self.assertIn(code, {d["code"] for d in errors}, report)
        if needle:
            self.assertTrue(any(needle in d["message"] for d in errors), report)

    def build_and_run(self, source, expected_exit=0, expected_stdout=None):
        src = self.root / "main.cx"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
        if expected_stdout is not None:
            self.assertEqual(run.stdout.splitlines(), expected_stdout, run.stderr)
        return run

    def test_generic_containers_negative_non_transfer_handoff(self):
        cases = [
            ("ArrayList<Shared<u32>>", "var c = ArrayList<Shared<u32>>.new(); c.push(Shared.new(1 as u32));"),
            ("InlineList<Shared<u32>, 4>", "var c = InlineList<Shared<u32>, 4>.new(); discard c.try_push(Shared.new(1 as u32));"),
            ("SmallList<Shared<u32>, 4>", "var c = SmallList<Shared<u32>, 4>.new(); c.push(Shared.new(1 as u32));"),
            ("Deque<Shared<u32>>", "var c = Deque<Shared<u32>>.new(); c.push_back(Shared.new(1 as u32));"),
            ("Map<u32, Shared<u32>>", "var c = Map<u32, Shared<u32>>.new(); discard c.insert(1, Shared.new(2 as u32));"),
            ("OrderedMap<u32, Shared<u32>>", "var c = OrderedMap<u32, Shared<u32>>.new(); discard c.insert(1, Shared.new(2 as u32));"),
            ("FrozenList<Shared<u32>>", "var tmp = ArrayList<Shared<u32>>.new(); tmp.push(Shared.new(1 as u32)); let c = (move tmp).freeze();"),
            ("Store<Shared<u32>>", "var c = Store<Shared<u32>>.new(); discard c.insert(Shared.new(1 as u32));"),
        ]
        for label, init in cases:
            with self.subTest(container=label):
                src = (
                    "module main;\n"
                    "import std::collection::ArrayList;\n"
                    "import std::collection::Deque;\n"
                    "import std::collection::FrozenList;\n"
                    "import std::collection::InlineList;\n"
                    "import std::collection::Map;\n"
                    "import std::collection::OrderedMap;\n"
                    "import std::collection::SmallList;\n"
                    "import std::collection::Store;\n"
                    "import std::shared::Shared;\n"
                    "import std::thread;\n"
                    "fn main() {\n"
                    f"    {init}\n"
                    "    let h = thread::start(fn [move c](): u32 => 0);\n"
                    "    discard (move h).join();\n"
                    "}\n"
                )
                self.check_reject(src, "E0863", "Transfer")

    def test_generic_containers_positive_and_drop_counts(self):
        src = """module main;
import std::collection::ArrayList;
import std::collection::Deque;
import std::collection::FrozenList;
import std::collection::InlineList;
import std::collection::Map;
import std::collection::OrderedMap;
import std::collection::OrderedSet;
import std::collection::SmallList;
import std::collection::Store;
import std::io;
import std::atomic::Atomic;
import std::ops;
import std::thread;

static DROPS: Atomic<u32> = Atomic.new(0);
static ORDER_ACC: Atomic<u32> = Atomic.new(0);

struct Item impl ops::Eq, ops::Order {
    id: u32;
}

fn Item.eq(self: &Self, other: &Self): bool => self.id == other.id;
fn Item.compare(self: &Self, other: &Self): ops::Ordering {
    if (self.id < other.id) { return .less; }
    if (self.id > other.id) { return .greater; }
    return .equal;
}

drop fn Item(self: &mut Item) {
    let prev = DROPS.fetch_add_wrapping(1);
    discard prev;
    let cur = ORDER_ACC.load();
    ORDER_ACC.store(cur *% 10 +% self.id);
}

fn main(): i32 {
    // ArrayList: push 1,2,3, pop 3, drop remaining 1,2 in forward order -> 12
    {
        var al = ArrayList<Item>.new();
        al.push(Item { id: 1 });
        al.push(Item { id: 2 });
        al.push(Item { id: 3 });
        if let popped = al.pop() {
            discard move popped;
        }
        let h = thread::start(fn [move al](): usize => al.len());
        if ((move h).join() != 2) { return 1; }
    }
    if (DROPS.load() != 3 || ORDER_ACC.load() != 312) { return 2; }

    // InlineList + SmallList spill + Deque + Map + OrderedMap + FrozenList + Store
    DROPS.store(0);
    ORDER_ACC.store(0);
    {
        var il = InlineList<Item, 4>.new();
        discard il.try_push(Item { id: 1 });
        discard il.try_push(Item { id: 2 });
    }
    if (DROPS.load() != 2 || ORDER_ACC.load() != 12) { return 3; }

    DROPS.store(0);
    {
        var sl = SmallList<Item, 2>.new();
        sl.push(Item { id: 1 });
        sl.push(Item { id: 2 });
        sl.push(Item { id: 3 }); // spills to heap
    }
    if (DROPS.load() != 3) { return 4; }

    DROPS.store(0);
    {
        var dq = Deque<Item>.new();
        dq.push_back(Item { id: 1 });
        dq.push_back(Item { id: 2 });
        dq.push_front(Item { id: 3 });
        if let f = dq.pop_front() { discard move f; }
    }
    if (DROPS.load() != 3) { return 5; }

    DROPS.store(0);
    {
        var mp = Map<u32, Item>.new();
        discard mp.insert(10, Item { id: 1 });
        discard mp.insert(20, Item { id: 2 });
        discard mp.remove(&10);
    }
    if (DROPS.load() != 2) { return 6; }

    DROPS.store(0);
    {
        var om = OrderedMap<Item, Item>.new();
        discard om.insert(Item { id: 1 }, Item { id: 2 });
        discard om.insert(Item { id: 3 }, Item { id: 4 });
    }
    if (DROPS.load() != 4) { return 7; }

    DROPS.store(0);
    {
        var fl_src = ArrayList<Item>.new();
        fl_src.push(Item { id: 1 });
        fl_src.push(Item { id: 2 });
        let fl = (move fl_src).freeze();
        if (fl.len() != 2) { return 8; }
    }
    if (DROPS.load() != 2) { return 9; }

    DROPS.store(0);
    {
        var st = Store<Item>.new();
        let k1 = st.insert(Item { id: 1 });
        let k2 = st.insert(Item { id: 2 });
        if let removed = st.remove(k1) { discard move removed; }
        if (st.get(k2) == null) { return 10; }
    }
    if (DROPS.load() != 2) { return 11; }

    discard io::println("ok");
    return 0;
}
"""
        self.build_and_run(src, expected_exit=0, expected_stdout=["ok"])

    def test_arena_contracts(self):
        # Arena is !Share
        self.check_reject(
            """module main;
import std::memory::AllocRef;
import std::memory::Arena;
import std::thread;
fn main() {
    let arena = Arena.new(AllocRef.heap());
    thread::scope(fn(s: &thread::Scope) {
        let h = s.start(fn(): usize {
            let _a = &arena;
            return 1;
        });
        discard (move h).join();
    });
}
""",
            "E0863",
            "Transfer",
        )
        # Arena.create rejects types with destructors (NoDrop)
        self.check_reject(
            """module main;
import std::memory::AllocRef;
import std::memory::Arena;
struct Res { x: u32; }
drop fn Res(self: &mut Res) {}
fn main() {
    let arena = Arena.new(AllocRef.heap());
    discard arena.create(Res { x: 1 });
}
""",
            "E0102",
        )
        # Arena Transfer + multiple create() borrows
        self.build_and_run(
            """module main;
import std::memory::AllocRef;
import std::memory::Arena;
import std::thread;
struct Node { val: u32; }
fn main(): i32 {
    let arena = Arena.new(AllocRef.heap());
    let a = arena.create(Node { val: 10 });
    let b = arena.create(Node { val: 32 });
    a.val += b.val;
    if (a.val != 42) { return 1; }
    let h = thread::start(fn [move arena](): u32 {
        let c = arena.create(Node { val: 7 });
        return c.val;
    });
    if ((move h).join() != 7) { return 2; }
    return 0;
}
""",
            expected_exit=0,
        )

    def test_sync_and_thread_handoffs(self):
        # Non-Share inside AtomicShared fails thread::start
        self.check_reject(
            """module main;
import std::cell::Cell;
import std::sync::AtomicShared;
import std::thread;
fn main() {
    let x = AtomicShared.new(Cell.new(1 as u32));
    let h = thread::start(fn [move x](): u32 => x.get().get());
    discard (move h).join();
}
""",
            "E0863",
        )
        # Non-Transfer inside Mutex/RwLock/Once/mpsc/MainThread fails Transfer
        for label, body in [
            ("Mutex<Shared<u32>>", "let x = Mutex.new(Shared.new(1 as u32));"),
            ("RwLock<Shared<u32>>", "let x = RwLock.new(Shared.new(1 as u32));"),
            ("Once<Shared<u32>>", "let x: Once<Shared<u32>> = Once.new();"),
            ("Channel<Shared<u32>>", "let x = mpsc::channel<Shared<u32>>(2);"),
            ("MainThread<u32>", "let x = MainThread.new(1 as u32);"),
        ]:
            with self.subTest(sync=label):
                self.check_reject(
                    "module main;\n"
                    "import std::shared::Shared;\n"
                    "import std::sync::Mutex;\n"
                    "import std::sync::Once;\n"
                    "import std::sync::RwLock;\n"
                    "import std::sync::mpsc;\n"
                    "import std::thread;\n"
                    "import std::thread::MainThread;\n"
                    "fn main() {\n"
                    f"    {body}\n"
                    "    let h = thread::start(fn [move x](): u32 => 0);\n"
                    "    discard (move h).join();\n"
                    "}\n",
                    "E0863",
                    "Transfer",
                )

        # Positive + drop-count == 1 across AtomicShared, mpsc, JoinHandle unclaimed, Once
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::sync::Once;
import std::sync::RwLock;
import std::sync::mpsc;
import std::thread;
import std::time::Duration;

static DROPS: Atomic<u32> = Atomic.new(0);
static CHILD_DROPS: Atomic<u32> = Atomic.new(0);

struct Tracked { v: u32; }
drop fn Tracked(self: &mut Tracked) {
    discard DROPS.fetch_add_wrapping(1);
}

struct ChildTracked { v: u32; }
drop fn ChildTracked(self: &mut ChildTracked) {
    discard CHILD_DROPS.fetch_add_wrapping_explicit(1, .acq_rel);
}

fn main(): i32 {
    // AtomicShared multi-thread drop == 1
    {
        let a = AtomicShared.new(Tracked { v: 1 });
        let b = a.clone();
        let h = thread::start(fn [move b](): u32 => b.get().v);
        if ((move h).join() != 1) { return 1; }
    }
    if (DROPS.load() != 1) { return 2; }

    // mpsc channel drops queued unreceived value once
    DROPS.store(0);
    {
        let ch = mpsc::channel<Tracked>(4);
        discard ch.sender.send(Tracked { v: 9 });
    }
    if (DROPS.load() != 1) { return 3; }

    // JoinHandle unclaimed result drops once when handle and child finish
    CHILD_DROPS.store_explicit(0, .release);
    {
        let h = thread::start(fn(): ChildTracked => ChildTracked { v: 5 });
        discard move h;
    }
    var wait_ms: u32 = 0;
    while (CHILD_DROPS.load_explicit(.acquire) == 0 && wait_ms < 2000) {
        thread::sleep(Duration.from_millis(1));
        wait_ms += 1;
    }
    if (CHILD_DROPS.load_explicit(.acquire) != 1) { return 7; }

    // Once COMPLETE vs INCOMPLETE drop count:
    let once_done: Once<Tracked> = Once.new();
    let once_empty: Once<Tracked> = Once.new();
    DROPS.store(0);
    {
        let o1 = Once<Tracked>.new();
        discard o1.get_or_init(fn(): Tracked => Tracked { v: 3 });
        let o2 = Once<Tracked>.new();
        discard o2.is_completed();
    }
    if (DROPS.load() != 1) { return 4; }
    discard move once_done;
    discard move once_empty;

    // Mutex + RwLock drop count
    DROPS.store(0);
    {
        let mu = Mutex.new(Tracked { v: 11 });
        let rw = RwLock.new(Tracked { v: 12 });
        let g1 = mu.lock();
        let g2 = rw.read();
        if (g1.get().v + g2.get().v != 23) { return 5; }
    }
    if (DROPS.load() != 2) { return 6; }
    return 0;
}
""",
            expected_exit=0,
        )

    def test_erased_owners_and_soundness_fixes(self):
        # 1. Response.chunked rejects unverified non-Transfer ChunkProducer (requires TransferChunkProducer)
        self.check_reject(
            """module main;
import std::collection::ArrayList;
import std::http::message::ChunkPoll;
import std::http::message::Response;
import std::shared::Shared;
fn main() {
    let s = Shared.new(1 as u32);
    discard Response.chunked(
        200,
        "text/plain",
        new fn [move s](buf: &mut ArrayList<u8>): ChunkPoll {
            discard s.get();
            discard buf;
            return .done;
        }
    );
}
""",
            "E0102",
            "TransferChunkProducer",
        )
        # 2. TransferChunkProducer / Response.chunked_transfer rejects non-Transfer closure
        self.check_reject(
            """module main;
import std::collection::ArrayList;
import std::http::message::ChunkPoll;
import std::http::message::Response;
import std::shared::Shared;
fn main() {
    let s = Shared.new(1 as u32);
    discard Response.chunked_transfer(
        200,
        "text/plain",
        fn [move s](buf: &mut ArrayList<u8>): ChunkPoll {
            discard s.get();
            discard buf;
            return .done;
        }
    );
}
""",
            "E0863",
            "Transfer",
        )
        # 3. TransferUpgradeCallback / Response.upgrade_transfer rejects non-Transfer closure
        self.check_reject(
            """module main;
import std::context::Context;
import std::http::message::Response;
import std::http::message::UpgradeStream;
import std::shared::Shared;
fn main() {
    let s = Shared.new(1 as u32);
    discard Response.upgrade_transfer(
        101,
        fn [move s](_us: &mut UpgradeStream, _ctx: &Context) {
            discard s.get();
        }
    );
}
""",
            "E0863",
            "Transfer",
        )
        # 4. RawUpgradeAdapter is !Transfer and from_ref is pub(std) (cannot be called from user code)
        self.check_reject(
            """module main;
import std::http::websocket::transport::RawUpgradeAdapter;
import std::thread;
fn check_transfer(a: RawUpgradeAdapter) {
    let h = thread::start(fn [move a](): u32 => 0);
    discard (move h).join();
}
fn main() {}
""",
            "E0863",
            "Transfer",
        )
        self.check_reject(
            """module main;
import std::http::message::UpgradeStream;
import std::http::websocket::transport::RawUpgradeAdapter;
fn escape(u: &mut UpgradeStream): RawUpgradeAdapter {
    return RawUpgradeAdapter.from_ref(u);
}
fn main() {}
""",
            "E0111",
        )
        # 5. Check Pool.connect_mysql + compress::enable_zlib + MySqlConfig.clone (typecheck/borrow check)
        self.check_ok(
            """module main;
import std::sql::mysql::compress;
import std::sql::mysql::conn::MySqlConfig;
import std::sql::pool::Pool;
import std::sql::pool::PoolConfig;

fn main() {
    var cfg = MySqlConfig.default();
    compress::enable_zlib(&mut cfg);
    let cloned = cfg.clone();
    discard Pool.connect_mysql(&cloned, PoolConfig.default());
}
"""
        )
        # 6. Positive runtime: TransferChunkProducer + AllocRef.shared drop count
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::http::message::ChunkPoll;
import std::http::message::Response;
import std::http::message::ResponseBody;
import std::memory::AllocRef;
import std::memory::core::Heap;
import std::memory::testing::Counting;
import std::sync::AtomicShared;
import std::thread;

fn main(): i32 {
    // Response created with Response.chunked_transfer is Transfer and runnable across threads
    let counter = AtomicShared.new(Atomic<u32>.new(0));
    let c2 = counter.clone();
    let resp = Response.chunked_transfer(
        200,
        "text/plain",
        fn [move c2](_buf: &mut ArrayList<u8>): ChunkPoll {
            discard c2.get().fetch_add_wrapping(1);
            return .done;
        }
    );
    if (resp.status.code != 200) { return 1; }
    let h = thread::start(fn [move resp](): u32 {
        var r = move resp;
        var buf = ArrayList<u8>.new();
        match &mut r.body {
            .stream { produce } => {
                discard produce.next(&mut buf);
            },
            _ => { return 2; },
        }
        return 0;
    });
    if ((move h).join() != 0) { return 5; }
    if (counter.get().load() != 1) { return 6; }

    // AllocRef.shared drop count and allocation tracking
    let alloc_arc = AtomicShared.new(Counting<Heap>.new(Heap {}));
    {
        let aref = AllocRef.shared(alloc_arc.clone());
        var list = ArrayList<u32>.using(move aref);
        list.push(42);
        if (list[0] != 42) { return 3; }
    }
    if (alloc_arc.get().live_blocks() != 0) { return 4; }
    return 0;
}
""",
            expected_exit=0,
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
