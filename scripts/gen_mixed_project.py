"""Deterministic generator for a synthetic multi-module Agni package exercising
generics, interface constraints, closures, async/await, error propagation,
custom destructors, linear resources, projected accessors, and re-exports.

Usage:
    python -I scripts/gen_mixed_project.py --out DIR [--edit OP] [--salt N]

Edit ops (pure functions of (edit, salt); rerunning rewrites only changed files):
    none          Base package (valid, compiles and runs cleanly).
    private-body  Changes a private leaf function body in src/ops.agni using salt.
    public        Changes a public constant and public function signature in src/ops.agni using salt.
    new-instance  Adds a new concrete generic instantiation (u32) in src/main.agni.
    invalid       Introduces a deliberate type error in src/ops.agni (expected_exit is null).
    warning       Introduces a clean compiler warning (unused private fn, W0927) with base semantics.

Outputs JSON summary to stdout:
    {"format_version": 1, "digest": "...", "expected_exit": <int|null>, "changed": <int|[paths]>}
"""
import argparse
import hashlib
import json
from pathlib import Path

FORMAT_VERSION = 1
EDITS = ("none", "private-body", "public", "new-instance", "invalid", "warning")
EXIT_MOD = 97


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def tree_digest(files: dict[str, bytes]) -> str:
    """Order-independent digest over relative POSIX paths and exact file bytes."""
    h = hashlib.sha256()
    for path in sorted(files):
        h.update(path.encode("utf-8"))
        h.update(b"\0")
        h.update(files[path])
        h.update(b"\0")
    return h.hexdigest()


def _eval_expected_exit(edit: str, salt: int) -> int | None:
    if edit == "invalid":
        return None

    # traits.agni
    u1_score = 4 * 5  # Unit { weight: 4, priority: 5 }
    u2_score = 3 * 9  # Unit { weight: 3, priority: 9 }
    best_unit = max(u1_score, u2_score)
    g1_score = 6 + 7  # Gauge { level: 6, bias: 7 }
    g2_score = 8 + 2  # Gauge { level: 8, bias: 2 }
    best_gauge = max(g1_score, g2_score)

    # nested generic instantiations: i64, i32, u64 (+ u32 for new-instance)
    g_i64 = 11 + 11
    g_i32 = 13 + 13
    g_u64 = 17 + 17
    g_extra = (19 + (salt % 11)) * 2 if edit == "new-instance" else 0

    # ops.agni: leaf_adjust, public_bias, scale_value
    leaf_delta = 2 + (salt % 29) if edit == "private-body" else 1
    public_bias = 3 + (salt % 13) if edit == "public" else 3
    extra_arg = (salt % 7) if edit == "public" else 0
    leaf_val = 10 + leaf_delta + public_bias + extra_arg

    # closure captures
    nums = (1, 2, 3, 4, 5)
    scale = 3
    mapped_sum = sum(x * scale for x in nums)
    odd_acc = sum(x for x in nums if x % 2 == 1)

    # async chain: compute_step(x) = x * 2 + 1
    def compute_step(x: int) -> int:
        return x * 2 + 1

    a = compute_step(5)
    b = compute_step(a)
    c = compute_step(b)
    async_sum = a + b + c

    # error propagation
    ok_port = 8080 % 100
    err_code = 3  # 70000 -> overflow -> 3

    # linear resource + destructor
    receipt = (7 * 10 + 42) % 100

    # projected accessor
    projected = 23

    total = (
        best_unit
        + best_gauge
        + g_i64
        + g_i32
        + g_u64
        + g_extra
        + leaf_val
        + mapped_sum
        + odd_acc
        + async_sum
        + ok_port
        + err_code
        + receipt
        + projected
    )
    return total % EXIT_MOD


def _gen_agni_toml() -> str:
    return (
        "[package]\n"
        'entry = "src/main.agni"\n'
        'name = "mixed_fixture"\n'
        'version = "0.1.0"\n'
    )


def _gen_traits() -> str:
    return """module traits;

pub interface Metric {
    fn score(): i64;
}

pub struct Unit: Metric {
    pub weight: i64;
    pub priority: i64;
}

pub fn Unit.score(): i64 => self.weight * self.priority;

pub struct Gauge: Metric {
    pub level: i64;
    pub bias: i64;
}

pub fn Gauge.score(): i64 => self.level + self.bias;

pub struct Pair<A, B> {
    pub first: A;
    pub second: B;
}

pub fn identity<T: Copy>(value: T): T {
    return value;
}

pub fn wrap_pair<T: Copy>(value: T): Pair<T, T> {
    let a = identity<T>(value);
    let b = identity<T>(value);
    return Pair<T, T> { first: a, second: b };
}

pub fn best_score<ref T: Metric>(a: &T, b: &T): i64 {
    let sa = a.score();
    let sb = b.score();
    return if (sa >= sb) { sa } else { sb };
}
"""


def _gen_ops(edit: str, salt: int) -> str:
    leaf_delta = 2 + (salt % 29) if edit == "private-body" else 1
    public_bias = 3 + (salt % 13) if edit == "public" else 3
    if edit == "public":
        scale_fn = (
            "pub fn scale_value(x: i64, extra: i64): i64 {\n"
            "    return leaf_adjust(x) + PUBLIC_BIAS + extra;\n"
            "}\n"
        )
    else:
        scale_fn = (
            "pub fn scale_value(x: i64): i64 {\n"
            "    return leaf_adjust(x) + PUBLIC_BIAS;\n"
            "}\n"
        )

    invalid_line = '    let broken: i64 = "bad_type";\n    return broken;\n' if edit == "invalid" else f"    return x + {leaf_delta};\n"
    warning_block = (
        "\nfn unused_warning_helper(v: i64): i64 {\n"
        "    return v + 1;\n"
        "}\n"
        if edit == "warning"
        else ""
    )

    return f"""module ops;

pub const PUBLIC_BIAS: i64 = {public_bias};

pub enum ParseErr {{
    empty,
    overflow,
}}

pub enum ConfigErr {{
    missing_key,
    bad_value wraps ParseErr,
}}

pub fn parse_port(v: i64): i64 fails ParseErr {{
    if (v <= 0) {{
        return err(.empty);
    }}
    if (v > 65535) {{
        return err(.overflow);
    }}
    return ok(v);
}}

pub fn load_port(raw: i64): i64 fails ConfigErr {{
    if (raw == -1) {{
        return err(.missing_key);
    }}
    let p = try parse_port(raw);
    return ok(p);
}}

pub struct Holder {{
    pub value: i64;
}}

pub fn Holder.get_value(): i64 {{
    return self.value;
}}

pub fn project_value(h: &Holder): i64 {{
    return h.value;
}}

pub struct GuardedToken {{
    tag: i64;
}}

drop fn GuardedToken(self: &mut GuardedToken) {{
    self.tag = 0;
}}

pub fn use_guarded(tag: i64): i64 {{
    let g = GuardedToken {{ tag: tag }};
    return g.tag;
}}

pub linear struct CommitToken {{
    id: i64;
    amount: i64;
}}

pub fn begin_tx(id: i64, amount: i64): CommitToken {{
    return CommitToken {{ id: id, amount: amount }};
}}

pub fn commit_tx(token: CommitToken): i64 {{
    let CommitToken {{ id, amount }} = move token;
    return (id * 10 + amount) % 100;
}}

fn leaf_adjust(x: i64): i64 {{
{invalid_line}}}

{scale_fn}
fn apply_all<F: Fn(i64): i64>(xs: Slice<i64>, f: &F): i64 {{
    var sum: i64 = 0;
    var i: usize = 0;
    while (i < xs.len()) {{
        sum += f(xs[i]);
        i += 1;
    }}
    return sum;
}}

fn fold_mut<F: FnMut(i64)>(xs: Slice<i64>, f: &mut F) {{
    var i: usize = 0;
    while (i < xs.len()) {{
        f(xs[i]);
        i += 1;
    }}
}}

pub fn closure_total(scale: i64): i64 {{
    let nums: i64[5] = [1, 2, 3, 4, 5];
    let mapper = fn(x: i64): i64 => x * scale;
    let mapped = apply_all(&nums, &mapper);

    var acc: i64 = 0;
    var counter = fn(x: i64) {{
        if (x % 2 == 1) {{
            acc += x;
        }}
    }};
    fold_mut(&nums, &mut counter);
    return mapped + acc;
}}

pub async fn compute_step(x: i64): i64 {{
    return x * 2 + 1;
}}

pub async fn run_chain(seed: i64): i64 {{
    let a = await compute_step(seed);
    let b = await compute_step(a);
    let c = await compute_step(b);
    return a + b + c;
}}
{warning_block}"""


def _gen_facade() -> str:
    return """module facade;

pub import traits::Metric;
pub import traits::Unit;
pub import traits::Gauge;
pub import traits::Pair;
pub import traits::wrap_pair;
pub import traits::best_score;
pub import ops::Holder;
pub import ops::project_value;
pub import ops::load_port;
pub import ops::closure_total;
pub import ops::run_chain;
pub import ops::begin_tx;
pub import ops::commit_tx;
pub import ops::use_guarded;
pub import ops::scale_value;
pub import ops::PUBLIC_BIAS;
"""


def _gen_main(edit: str, salt: int) -> str:
    if edit == "public":
        extra_arg = salt % 7
        scale_call = f"facade::scale_value(10, {extra_arg})"
    else:
        scale_call = "facade::scale_value(10)"

    if edit == "new-instance":
        seed_u32 = 19 + (salt % 11)
        extra_generic = (
            f"    let p_u32 = facade::wrap_pair<u32>({seed_u32} as u32);\n"
            "    let g_extra: i64 = (p_u32.first as i64) + (p_u32.second as i64);\n"
        )
    else:
        extra_generic = "    let g_extra: i64 = 0;\n"

    return f"""module main;

import std::task;
import facade;

fn main(): i32 {{
    let u1 = facade::Unit {{ weight: 4, priority: 5 }};
    let u2 = facade::Unit {{ weight: 3, priority: 9 }};
    let best_unit = facade::best_score(&u1, &u2);

    let g1 = facade::Gauge {{ level: 6, bias: 7 }};
    let g2 = facade::Gauge {{ level: 8, bias: 2 }};
    let best_gauge = facade::best_score(&g1, &g2);

    let p_i64 = facade::wrap_pair<i64>(11);
    let p_i32 = facade::wrap_pair<i32>(13 as i32);
    let p_u64 = facade::wrap_pair<u64>(17 as u64);
    let g_i64: i64 = p_i64.first + p_i64.second;
    let g_i32: i64 = (p_i32.first as i64) + (p_i32.second as i64);
    let g_u64: i64 = (p_u64.first as i64) + (p_u64.second as i64);
{extra_generic}
    let leaf_val = {scale_call};
    let closure_val = facade::closure_total(3);
    let async_val = task::block_on(facade::run_chain(5));

    let ok_port = match facade::load_port(8080) {{
        ok(p) => p % 100,
        err(_e) => -1,
    }};
    let err_code = match facade::load_port(70000) {{
        ok(_p) => 0,
        err(e) => match move e {{
            .missing_key => 1,
            .bad_value {{ cause }} => match move cause {{
                .empty => 2,
                .overflow => 3,
            }},
        }},
    }};

    let tx = facade::begin_tx(7, 42);
    let receipt = facade::commit_tx(move tx);
    let holder = facade::Holder {{ value: facade::use_guarded(23) }};
    let projected = holder.get_value();
    let _proj_fn = facade::project_value(&holder);

    let total: i64 = best_unit + best_gauge + g_i64 + g_i32 + g_u64 + g_extra
        + leaf_val + closure_val + async_val + ok_port + err_code + receipt + projected;
    return (total % {EXIT_MOD}) as i32;
}}
"""


def generate(edit: str = "none", salt: int = 1) -> tuple[dict[str, bytes], dict]:
    if edit not in EDITS:
        raise ValueError(f"unknown edit {edit!r}; expected one of {EDITS}")
    if salt < 1:
        raise ValueError(f"salt must be >= 1, got {salt}")

    expected_exit = _eval_expected_exit(edit, salt)
    meta = {
        "format_version": FORMAT_VERSION,
        "fixture": "mixed",
        "edit": edit,
        "salt": salt,
        "expected_exit": expected_exit,
    }
    raw: dict[str, str] = {
        "agni.toml": _gen_agni_toml(),
        "project.json": json.dumps(meta, sort_keys=True, indent=1) + "\n",
        "src/traits.agni": _gen_traits(),
        "src/ops.agni": _gen_ops(edit, salt),
        "src/facade.agni": _gen_facade(),
        "src/main.agni": _gen_main(edit, salt),
    }
    files = {path: text.encode("utf-8") for path, text in sorted(raw.items())}
    return files, meta


def write_tree(out: Path, files: dict[str, bytes]) -> list[str]:
    previous = out / "project.json"
    if previous.exists():
        try:
            old = json.loads(previous.read_text(encoding="utf-8"))
        except (json.JSONDecodeError, UnicodeDecodeError):
            old = None
        new = json.loads(files["project.json"].decode("utf-8"))
        same = (
            isinstance(old, dict)
            and old.get("format_version") == new["format_version"]
            and old.get("fixture") == new["fixture"]
        )
        if not same:
            raise SystemExit(f"{out} holds a different generated project; use an empty directory")
    elif out.exists() and any(out.iterdir()):
        raise SystemExit(f"{out} is not empty and holds no generated project")

    changed: list[str] = []
    for path in sorted(files):
        target = out / path
        if target.exists() and target.read_bytes() == files[path]:
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(files[path])
        changed.append(path)
    return changed


def _positive(text: str) -> int:
    value = int(text)
    if value < 1:
        raise argparse.ArgumentTypeError(f"must be >= 1, got {value}")
    return value


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--out", required=True, help="Output package directory.")
    parser.add_argument("--edit", choices=EDITS, default="none", help="Reversible edit mode.")
    parser.add_argument("--salt", type=_positive, default=1, help="Positive edit salt (>= 1).")
    args = parser.parse_args(argv)

    out = Path(args.out)
    existed = (out / "project.json").exists()
    files, meta = generate(args.edit, args.salt)
    changed = write_tree(out, files)
    summary = {
        "format_version": meta["format_version"],
        "digest": tree_digest(files),
        "expected_exit": meta["expected_exit"],
        "changed": changed if existed else len(changed),
    }
    print(json.dumps(summary, indent=1))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
