"""Regression tests for Kiln Batch 6 Change Set F (FR-27, FR-392, FR-197, FR-220, FR-35, FR-110, FR-4)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
EXE = ".exe" if os.name == "nt" else ""


def _default_compiler() -> Path:
    exe = f"agni{EXE}"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnBatch6BorrowTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-borrow-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            AGNI_COLOR="never",
        )

    def _write(self, rel: str, code: str) -> Path:
        path = self.tmp / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(code, encoding="utf-8")
        return path

    def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(["check", str(src), "--format", "json", *extra])
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_json(
        self,
        src: Path,
        exe: Path,
        cache_dir: Path,
        *extra: str,
    ) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(
            ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json", *extra]
        )
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_and_run(
        self,
        src: Path,
        *,
        release: bool = False,
        expect_exit: int = 0,
        suffix: str = "",
        cache_dir: Path | None = None,
    ) -> subprocess.CompletedProcess[str]:
        mode = "rel" if release else "dbg"
        exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
        cache = cache_dir or (self.tmp / f"cache-{mode}")
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
        if release:
            args.append("--release")
        build = self._run(args)
        self.assertEqual(
            build.returncode,
            0,
            msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
        )
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(
            run.returncode,
            expect_exit,
            msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
        )
        return run

    @staticmethod
    def _diag_text(diag: dict) -> str:
        parts: list[str] = []
        for key in ("message", "help", "note"):
            val = diag.get(key)
            if isinstance(val, str):
                parts.append(val)
        for key in ("notes", "helps", "hints", "suggestions"):
            items = diag.get(key)
            if isinstance(items, list):
                for item in items:
                    if isinstance(item, str):
                        parts.append(item)
                    elif isinstance(item, dict):
                        for sub in ("message", "text", "replacement"):
                            if isinstance(item.get(sub), str):
                                parts.append(item[sub])
        for rel in diag.get("related") or []:
            if isinstance(rel, dict) and isinstance(rel.get("message"), str):
                parts.append(rel["message"])
        return "\n".join(parts)

    def _assert_check_ok(self, name: str, code: str) -> Path:
        src = self._write(f"{name}.agni", code)
        res, _ = self._check_json(src)
        self.assertEqual(
            res.returncode,
            0,
            msg=f"{name} expected check ok, got rc={res.returncode}:\n{res.stdout}\n{res.stderr}",
        )
        return src

    def _assert_diags(
        self,
        label: str,
        res: subprocess.CompletedProcess[str],
        data: dict,
        *,
        codes: set[str] | None = None,
        contains: tuple[str, ...] = (),
        forbid_ci: tuple[str, ...] = (),
    ) -> list[dict]:
        self.assertNotEqual(
            res.returncode,
            0,
            msg=f"{label} expected rejection, got ok:\n{res.stdout}\n{res.stderr}",
        )
        diags = data.get("diagnostics") or []
        self.assertTrue(diags, msg=f"{label} expected diagnostics, got:\n{res.stdout}\n{res.stderr}")
        got_codes = {d.get("code") for d in diags if d.get("code")}
        if codes is not None:
            self.assertTrue(
                got_codes & codes,
                msg=f"{label}: expected one of {sorted(codes)}, got {sorted(got_codes)}\n{data}",
            )
            matching = [d for d in diags if d.get("code") in codes]
        else:
            matching = diags
        combined = "\n".join(
            part
            for d in matching
            for part in (
                d.get("message", ""),
                " ".join(
                    n if isinstance(n, str) else (n.get("message", "") if isinstance(n, dict) else "")
                    for n in (d.get("notes") or [])
                ),
                " ".join(
                    r.get("message", "") for r in (d.get("related") or []) if isinstance(r, dict)
                ),
                self._diag_text(d),
            )
            if part
        )
        for needle in contains:
            self.assertIn(needle, combined, msg=f"{label}: missing {needle!r} in:\n{combined}")
        combined_lower = combined.lower()
        for bad in forbid_ci:
            self.assertNotIn(bad.lower(), combined_lower, msg=f"{label}: unexpected {bad!r} in:\n{combined}")
        return matching

    def _assert_check_err(
        self,
        name: str,
        code: str,
        *,
        codes: set[str] | None = None,
        contains: tuple[str, ...] = (),
        forbid_ci: tuple[str, ...] = (),
    ) -> list[dict]:
        src = self._write(f"{name}.agni", code)
        res, data = self._check_json(src)
        return self._assert_diags(
            f"check:{name}",
            res,
            data,
            codes=codes,
            contains=contains,
            forbid_ci=forbid_ci,
        )

    def test_07b_to_07e_nested_borrowed_views_and_safe_alternatives(self) -> None:
        # Negative: preserved nested-view / self-referential ref struct restrictions
        neg_cases = (
            (
                "07_ref_struct_slice_stringview",
                """module main;
import std::string::StringView;
ref struct Names {
    all: Slice<StringView>;
}
fn main() {}
""",
                {"E0207", "E0902"},
            ),
            (
                "07_self_ref_struct",
                """module main;
ref struct Node {
    next: &Node;
}
fn main() {}
""",
                {"E0207", "E0902"},
            ),
            (
                "07_inner_string_expires_while_slice_live",
                """module main;
import std::string::String;
import std::string::StringView;

fn first(xs: Slice<StringView>): StringView from xs {
    return xs[0];
}

fn main(): usize {
    var arr: StringView[2] = ["init", "static"];
    {
        let s = String::from("inner");
        arr[0] = s.view();
    }
    let xs: Slice<StringView> = &arr;
    let keep = first(xs);
    return keep.byte_len();
}
""",
                {"E0204"},
            ),
            (
                "07_outer_array_expires_while_slice_live",
                """module main;
import std::slice;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    let s = String::from("outer");
    var keep: Slice<StringView> = slice::empty();
    {
        let arr: StringView[2] = [s.view(), "two"];
        keep = &arr;
    }
    return keep.len();
}
""",
                {"E0204"},
            ),
            (
                "07_return_slice_stringview_err",
                """module main;
import std::string::StringView;

fn pick_slice(c: bool, a: Slice<StringView>, b: Slice<StringView>): Slice<StringView> {
    if (c) {
        return a;
    }
    return b;
}

fn main() {}
""",
                {"E0902"},
            ),
            (
                "07_mutate_outer_array_while_slice_borrowed",
                """module main;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    let s = String::from("alpha");
    var arr: StringView[2] = [s.view(), "beta"];
    let xs: Slice<StringView> = &arr;
    arr[1] = "gamma";
    return xs[0].byte_len() + xs[1].byte_len();
}
""",
                {"E0202"},
            ),
            (
                "07_copy_elem_keeps_inner_text_borrowed_mut",
                """module main;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    var s = String::from("abc");
    let arr: StringView[2] = [s.view(), "zz"];
    let xs: Slice<StringView> = &arr;
    let first: StringView = xs[0];
    s.push_str("d");
    return first.byte_len();
}
""",
                {"E0202", "E0204"},
            ),
            (
                "07_copy_elem_keeps_inner_text_borrowed_drop",
                """module main;
import std::string::String;
import std::string::StringView;

fn main(): usize {
    var arr: StringView[2] = ["seed", "zz"];
    {
        let s = String::from("abc");
        arr[0] = s.view();
    }
    let xs: Slice<StringView> = &arr;
    let first: StringView = xs[0];
    return first.byte_len();
}
""",
                {"E0202", "E0204"},
            ),
        )
        for name, code, codes in neg_cases:
            with self.subTest(neg=name):
                self._assert_check_err(name, code, codes=codes)

        # Positive: direct Slice<StringView> patterns (both owners alive, empty, static,
        # distinct-owner branch join, and last-use release).
        direct_ok = self._assert_check_ok(
            "07_direct_slice_stringview_ok",
            """module main;
import std::slice;
import std::string::String;
import std::string::StringView;

fn total_bytes(xs: Slice<StringView>): usize {
    var sum: usize = 0;
    for (var i: usize = 0; i < xs.len(); i += 1) {
        sum += xs[i].byte_len();
    }
    return sum;
}

fn pick_first(c: bool, a: Slice<StringView>, b: Slice<StringView>): StringView {
    if (c) {
        return a[0];
    }
    return b[0];
}

fn main(): i32 {
    // Empty slice and static text literals
    let empty: Slice<StringView> = slice::empty();
    assert(total_bytes(empty) == 0);
    let statics: StringView[2] = ["hi", "agni"];
    assert(total_bytes(&statics) == 6);

    // Distinct-owner branch join + both owners alive + last-use release
    var s1 = String::from("alpha");
    var s2 = String::from("omega!");
    {
        var a1: StringView[2] = [s1.view(), "one"];
        var a2: StringView[2] = [s2.view(), "two"];
        let chosen_a = pick_first(true, &a1, &a2);
        let chosen_b = pick_first(false, &a1, &a2);
        let len_a = chosen_a.byte_len() + total_bytes(&a1);
        let len_b = chosen_b.byte_len() + total_bytes(&a2);
        assert(len_a == 13);
        assert(len_b == 15);
    }

    // After last use of chosen slices and descriptor arrays, text buffers may mutate freely
    s1.push_str("!!");
    s2.push_str("?");
    let a1_after: StringView[2] = [s1.view(), "three"];
    let a2_after: StringView[2] = [s2.view(), "two"];
    assert(s1.len() == 7);
    assert(s2.len() == 7);
    assert(total_bytes(&a1_after) == 12);
    assert(a2_after[0].byte_len() == 7);
    return 0;
}
""",
        )
        self._build_and_run(direct_ok, release=False)

        # Positive: single-owner indexed ref struct (1-level borrow, &IndexedNames methods,
        # sub-slicing, and returning IndexedNames with zero copying).
        indexed_ok = self._assert_check_ok(
            "07_indexed_names_ok",
            """module main;
import std::string::String;
import std::string::StringView;

struct NameSpan {
    start: usize;
    end: usize;
}

ref struct IndexedNames {
    text: StringView;
    spans: Slice<NameSpan>;
}

fn IndexedNames.count(): usize {
    return self.spans.len();
}

fn IndexedNames.name_at(i: usize): StringView from self {
    let sp = self.spans[i];
    return self.text.slice(sp.start, sp.end);
}

fn IndexedNames.sub(lo: usize, hi: usize): IndexedNames from self {
    return IndexedNames {
        text: self.text,
        spans: self.spans[lo..hi],
    };
}

fn make_indexed(text: StringView, spans: Slice<NameSpan>): IndexedNames {
    return IndexedNames {
        text: text,
        spans: spans,
    };
}

fn same_text(a: StringView, b: StringView): bool {
    return a.byte_len() == b.byte_len() && a.starts_with(b);
}

fn main(): i32 {
    let buf = String::from("alpha,beta,gamma");
    let spans: NameSpan[3] = [
        NameSpan { start: 0, end: 5 },
        NameSpan { start: 6, end: 10 },
        NameSpan { start: 11, end: 16 },
    ];
    let names = make_indexed(buf.view(), &spans);
    assert(names.count() == 3);
    assert(same_text(names.name_at(0), "alpha"));
    assert(same_text(names.name_at(1), "beta"));
    assert(same_text(names.name_at(2), "gamma"));

    let tail = names.sub(1, 3);
    assert(tail.count() == 2);
    assert(same_text(tail.name_at(0), "beta"));
    assert(same_text(tail.name_at(1), "gamma"));
    return 0;
}
""",
        )
        self._build_and_run(indexed_ok, release=False)
        self._build_and_run(indexed_ok, release=True)

    def test_10a_to_10c_frame_graph_callback_trials(self) -> None:
        # 10A: Owned callback `own FnOnce(&mut FrameCtx): void`
        owned_cb_ok = self._assert_check_ok(
            "10a_owned_fnonce_ok",
            """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;

static DROPS: Atomic<u32> = Atomic::new(0);

struct PassId {
    id: u32;
}

drop fn PassId(self: &mut PassId) {
    DROPS.fetch_add_wrapping(1);
}

struct FrameCtx {
    sum: u32;
    ran: u32;
}

struct PassOwned {
    culled: bool;
    cb: own FnOnce(&mut FrameCtx): void;
}

fn static_bump(ctx: &mut FrameCtx) {
    ctx.sum += 100;
    ctx.ran += 1;
}

fn add_owned_pass(passes: &mut ArrayList<PassOwned>, raw_id: u32, culled: bool) {
    let pid = PassId { id: raw_id };
    let cb: own FnOnce(&mut FrameCtx): void = new fn [move pid](ctx: &mut FrameCtx): void {
        ctx.sum += pid.id;
        ctx.ran += 1;
    };
    passes.push(PassOwned { culled: culled, cb: move cb });
}

fn add_static_pass(passes: &mut ArrayList<PassOwned>, culled: bool) {
    let cb: own FnOnce(&mut FrameCtx): void = new fn(ctx: &mut FrameCtx): void {
        static_bump(ctx);
    };
    passes.push(PassOwned { culled: culled, cb: move cb });
}

fn run_frame(passes: &mut ArrayList<PassOwned>, ctx: &mut FrameCtx) {
    while (true) {
        if let p = passes.pop() {
            if (!p.culled) {
                let f = move p.cb;
                f(ctx);
            }
            // Culled pass drops without calling; captured PassId must still drop once.
        } else {
            break;
        }
    }
}

fn main(): i32 {
    let d0 = DROPS.load();
    var passes = ArrayList<PassOwned>::new();
    var ctx = FrameCtx { sum: 0, ran: 0 };

    // Normal + culled + static pass
    add_owned_pass(&mut passes, 10, false);
    add_owned_pass(&mut passes, 20, true);
    add_owned_pass(&mut passes, 30, false);
    add_static_pass(&mut passes, false);
    run_frame(&mut passes, &mut ctx);
    assert(ctx.ran == 3);
    assert(ctx.sum == 140);
    assert(DROPS.load() - d0 == 3);

    // Cancelled / reset: clear without executing any callbacks
    add_owned_pass(&mut passes, 7, false);
    add_owned_pass(&mut passes, 9, false);
    passes.clear();
    assert(passes.len() == 0);
    assert(ctx.ran == 3);
    assert(DROPS.load() - d0 == 5);
    return 0;
}
""",
        )
        self._build_and_run(owned_cb_ok, release=False)

        # 10A negative: borrowing a capture inside `new fn` must be rejected
        self._assert_check_err(
            "10a_new_fn_borrow_capture_err",
            """module main;
struct FrameCtx {
    sum: u32;
}
fn make_bad(x: &u32): own FnOnce(&mut FrameCtx): void {
    return new fn(ctx: &mut FrameCtx): void {
        ctx.sum += *x;
    };
}
fn main() {}
""",
            codes={"E0102", "E0207"},
        )

        # 10B: Pass data + capture-free fn pointer + short &mut FrameCtx borrow
        data_fn_ok = self._assert_check_ok(
            "10b_pass_data_fn_ptr_ok",
            """module main;
import std::collection::ArrayList;

struct FrameCtx {
    slots: u32[4];
    executed: u32;
}

struct Pass {
    source: u32;
    dest: u32;
    scale: u32;
    culled: bool;
    run: fn(&mut FrameCtx, u32, u32, u32): void;
}

struct Graph {
    passes: ArrayList<Pass>;
}

fn draw(ctx: &mut FrameCtx, source: u32, dest: u32, scale: u32) {
    ctx.slots[dest as usize] = ctx.slots[source as usize] * scale;
    ctx.executed += 1;
}

fn helper(graph: &mut Graph, source: u32, dest: u32, scale: u32, culled: bool) {
    graph.passes.push(Pass {
        source: source,
        dest: dest,
        scale: scale,
        culled: culled,
        run: draw,
    });
}

fn execute_graph(graph: &mut Graph, ctx: &mut FrameCtx) {
    for (var i: usize = 0; i < graph.passes.len(); i += 1) {
        let p = &graph.passes[i];
        if (!p.culled) {
            let f = p.run;
            f(ctx, p.source, p.dest, p.scale);
        }
    }
}

fn main(): i32 {
    var graph = Graph { passes: ArrayList<Pass>::new() };
    var ctx = FrameCtx { slots: [2, 0, 0, 0], executed: 0 };

    // Warmup frame
    helper(&mut graph, 0, 1, 3, false);
    helper(&mut graph, 1, 2, 4, false);
    helper(&mut graph, 2, 3, 5, true);
    execute_graph(&mut graph, &mut ctx);
    assert(ctx.slots[1] == 6);
    assert(ctx.slots[2] == 24);
    assert(ctx.slots[3] == 0);
    assert(ctx.executed == 2);
    let warm_cap = graph.passes.capacity();
    assert(warm_cap >= 3);

    // Subsequent frames reuse capacity (0 new allocations after warmup)
    for (var frame: u32 = 0; frame < 5; frame += 1) {
        graph.passes.clear();
        ctx.slots[0] = frame + 1;
        ctx.slots[3] = 0;
        ctx.executed = 0;
        helper(&mut graph, 0, 1, 2, false);
        helper(&mut graph, 1, 2, 3, false);
        execute_graph(&mut graph, &mut ctx);
        assert(ctx.slots[2] == (frame + 1) * 6);
        assert(ctx.executed == 2);
        assert(graph.passes.capacity() == warm_cap);
    }

    // Reset lifecycle
    graph.passes.clear();
    assert(graph.passes.len() == 0);
    assert(graph.passes.capacity() == warm_cap);
    return 0;
}
""",
        )
        self._build_and_run(data_fn_ok, release=False)
        self._build_and_run(data_fn_ok, release=True)

        # 10C positive: inline owner-local borrowing closure (`a_owner_makes_closure` shape)
        borrow_local_ok = self._assert_check_ok(
            "10c_owner_makes_closure_ok",
            """module main;

fn apply(cb: &Fn(&mut u32): void, acc: &mut u32) {
    cb(acc);
}

fn main(): i32 {
    let bias: u32 = 7;
    var acc: u32 = 5;
    let cb = fn(out: &mut u32) {
        *out += bias;
    };
    let view: &Fn(&mut u32): void = &cb;
    apply(view, &mut acc);
    assert(acc == 12);
    return 0;
}
""",
        )
        self._build_and_run(borrow_local_ok, release=False)

        # 10C negative: helper storing closure borrowing param into `graph: &mut Graph` (`c_fr197_helper_arena` shape)
        self._assert_check_err(
            "10c_fr197_helper_arena_err",
            """module main;
import std::memory::AllocRef;
import std::memory::arena::{Arena, ArenaList};

fn register_pass(arena: &Arena, graph: &mut ArenaList<&Fn(&mut u32): void>, scale: &u32) {
    let cb = arena.create(fn [move scale](out: &mut u32) {
        *out += *scale;
    });
    graph.push(move cb);
}

fn main() {}
""",
            codes={"E0204"},
        )

    def test_11a_to_11c_module_cycles_and_method_placement(self) -> None:
        # 11A: Acyclic 3-module split (query_input -> query -> world, plus main)
        base = "m11a"
        self._write(
            f"{base}/query_input.agni",
            """module query_input;

pub struct QuerySpec {
    pub factor: u32;
}

pub fn make_spec(f: u32): QuerySpec {
    return QuerySpec { factor: f };
}
""",
        )
        query_path = self._write(
            f"{base}/query.agni",
            """module query;
import query_input;

pub fn eval_query(base: u32, spec: &query_input::QuerySpec): u32 {
    return base * spec.factor;
}
""",
        )
        self._write(
            f"{base}/world.agni",
            """module world;
import query_input;
import query;

pub struct World {
    pub seed: u32;
}

pub ref struct Prepared {
    pub val: &u32;
    pub spec: query_input::QuerySpec;
}

pub fn World.prepare(factor: u32): Prepared from self {
    return Prepared {
        val: &self.seed,
        spec: query_input::make_spec(factor),
    };
}

pub fn run_prepared(p: &Prepared): u32 {
    return query::eval_query(*p.val, &p.spec);
}
""",
        )
        main_path = self._write(
            f"{base}/main.agni",
            """module main;
import world;

fn main(): i32 {
    let w = world::World { seed: 6 };
    let p = w.prepare(7);
    assert(world::run_prepared(&p) == 42);
    return 0;
}
""",
        )
        warm_cache = self.tmp / "m11a-cache"
        self._build_and_run(main_path, release=False, suffix="_v1", cache_dir=warm_cache)

        # Warm rebuild after editing query.agni body (passes)
        query_path.write_text(
            """module query;
import query_input;

pub fn eval_query(base: u32, spec: &query_input::QuerySpec): u32 {
    return base * spec.factor + 1;
}
""",
            encoding="utf-8",
        )
        main_path.write_text(
            """module main;
import world;

fn main(): i32 {
    let w = world::World { seed: 6 };
    let p = w.prepare(7);
    assert(world::run_prepared(&p) == 43);
    return 0;
}
""",
            encoding="utf-8",
        )
        self._build_and_run(main_path, release=False, suffix="_v2", cache_dir=warm_cache)

        # Warm check after changing exported type in query_input.agni (catches mismatch)
        self._write(
            f"{base}/query_input.agni",
            """module query_input;
import std::string::StringView;

pub struct QuerySpec {
    pub factor: StringView;
}

pub fn make_spec(f: u32): QuerySpec {
    return QuerySpec { factor: "changed" };
}
""",
        )
        res, data = self._check_json(main_path, "--cache-root", str(warm_cache))
        self._assert_diags("m11a_exported_type_change", res, data)

        # 11B: Direct 2-module import cycle (a <-> b) rejected with E0901
        cyc = "m11b"
        self._write(
            f"{cyc}/a.agni",
            """module a;
import b;
pub fn fa(): i32 { return b::fb(); }
""",
        )
        self._write(
            f"{cyc}/b.agni",
            """module b;
import a;
pub fn fb(): i32 { return a::fa(); }
""",
        )
        cyc_main = self._write(
            f"{cyc}/main.agni",
            """module main;
import a;
fn main(): i32 { return a::fa(); }
""",
        )
        res, data = self._check_json(cyc_main)
        self._assert_diags("11b_direct_import_cycle", res, data, codes={"E0901"})

        # 11C negative: out-of-module inherent method rejected
        m11c_bad = "m11c_bad"
        self._write(
            f"{m11c_bad}/other.agni",
            """module other;
pub struct Thing {
    pub v: u32;
}
""",
        )
        bad_main = self._write(
            f"{m11c_bad}/main.agni",
            """module main;
import other;

pub fn other::Thing.extra(): u32 {
    return self.v + 1;
}

fn main(): i32 {
    let t = other::Thing { v: 1 };
    assert(t.extra() == 2);
    return 0;
}
""",
        )
        res, data = self._check_json(bad_main)
        self._assert_diags("11c_foreign_inherent_method", res, data, codes={"E0003", "E0415", "E0102"})

        # 11C positive: legal statement interface conformance in interface's module
        m11c_ok = "m11c_ok"
        self._write(
            f"{m11c_ok}/other.agni",
            """module other;
pub struct Thing {
    pub v: u32;
}
""",
        )
        ok_main = self._write(
            f"{m11c_ok}/main.agni",
            """module main;
import other;

pub interface LocalIface {
    fn extra(): u32;
}

other::Thing impl LocalIface;

pub fn other::Thing.extra(): u32 {
    return self.v + 10;
}

fn call_iface<T: LocalIface>(x: &T): u32 {
    return x.extra();
}

fn main(): i32 {
    let t = other::Thing { v: 32 };
    assert(t.extra() == 42);
    assert(call_iface(&t) == 42);
    return 0;
}
""",
        )
        self._build_and_run(ok_main, release=False)

    def test_15a_to_15d_returned_view_input_dependency(self) -> None:
        # 15A + 15B: scalar-by-value extraction & explicit `from a` narrowing
        pos_src = self._assert_check_ok(
            "15ab_returned_view_ok",
            """module main;
import std::string::StringView;

struct Item {
    code: u32;
    count: u32;
}

// 15A: scalar by value -> returned static StringView has no borrow on Item
fn label_for(code: u32): StringView {
    if (code == 1) {
        return "one";
    }
    return "other";
}

// 15B: explicit `from a` narrowing (FR-383 control)
fn pick(a: &u32, b: &u32): &u32 from a {
    discard b;
    return a;
}

fn main(): i32 {
    // 15A: mutate original struct immediately while returned StringView is still live
    var item = Item { code: 1, count: 10 };
    let label = label_for(item.code);
    item.code = 2;
    item.count = 99;
    assert(label.byte_len() == 3 && label.starts_with("one"));
    assert(item.code == 2 && item.count == 99);

    // 15B: mutate b while returned &u32 (from a) is still live
    let a: u32 = 42;
    var b: u32 = 1;
    let r = pick(&a, &b);
    b = 9;
    assert(*r == 42);
    assert(b == 9);
    return 0;
}
""",
        )
        self._build_and_run(pos_src, release=False)

        # 15C: conservative union without `from` keeps `b` borrowed
        self._assert_check_err(
            "15c_default_union_keeps_b_borrowed",
            """module main;

fn pick_default(a: &u32, b: &u32): &u32 {
    return a;
}

fn main(): u32 {
    let a: u32 = 10;
    var b: u32 = 20;
    let r = pick_default(&a, &b);
    b = 30;
    return *r;
}
""",
            codes={"E0202"},
        )

        # 15D: method without `from` defaults to `self`
        self._assert_check_err(
            "15d_method_default_self_borrow",
            """module main;

struct Holder {
    val: u32;
}

fn Holder.peek(other: &u32): &u32 {
    discard other;
    return &self.val;
}

fn main(): u32 {
    var h = Holder { val: 7 };
    let other: u32 = 9;
    let r = h.peek(&other);
    h.val = 12;
    return *r;
}
""",
            codes={"E0202"},
        )

    def test_16a_to_16c_lending_function_pointers(self) -> None:
        # 16A/16B: direct match enum-tag dispatch returning &u32 + generic static dispatch
        pos_src = self._assert_check_ok(
            "16ab_enum_and_generic_dispatch_ok",
            """module main;

struct BoxVal {
    x: u32;
    y: u32;
}

enum Field {
    x,
    y,
}

fn pick_field(b: &BoxVal, which: Field): &u32 from b {
    return match which {
        .x => &b.x,
        .y => &b.y,
    };
}

interface Getter {
    fn get(b: &BoxVal): &u32 from b;
}

struct GetX: Getter {}
struct GetY: Getter {}

fn GetX.get(b: &BoxVal): &u32 from b {
    return &b.x;
}

fn GetY.get(b: &BoxVal): &u32 from b {
    return &b.y;
}

fn fetch_generic<G: Getter>(g: &G, b: &BoxVal): &u32 from b {
    return g.get(b);
}

fn main(): i32 {
    let b = BoxVal { x: 11, y: 31 };
    let rx = pick_field(&b, Field::x);
    let ry = pick_field(&b, Field::y);
    assert(*rx + *ry == 42);

    let gx = GetX {};
    let gy = GetY {};
    let grx = fetch_generic(&gx, &b);
    let gry = fetch_generic(&gy, &b);
    assert(*grx == 11 && *gry == 31);
    return 0;
}
""",
        )
        self._build_and_run(pos_src, release=False)

        # 16C: lending function pointer type `fn(&Box): &u32` rejected cleanly
        self._assert_check_err(
            "16c_lending_fn_ptr_err",
            """module main;

struct BoxVal {
    x: u32;
}

type LendingFn = fn(&BoxVal): &u32;

fn main() {}
""",
            codes={"E0901", "E0102"},
        )


if __name__ == "__main__":
    unittest.main()
