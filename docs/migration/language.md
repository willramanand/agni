# Language migration guide

Revision IDs refer to the compiler repository. Run searches from your project
root. They locate candidates for review and may miss aliases, multiline code
and calls through wrappers. Check the entry point, rebuild and run your tests
with the same compiler revision. Keep both successful and failing cases.

## L2.3 — Read feature records in capability reports

Compiler revision `4e752f1ad` replaces two conflicting feature lists with
[capability schema 2.0](../architecture/feature-inventory.md). This change
affects readers of the former standalone schema 0.1 and project schema 1.0.
Request the current inventory with `agni capabilities --format json`.
Build and diagnostic reports keep their own version numbers.

Search integration code and stored reports with
`rg -n 'capabilities|unsupported_details|c_interop_checkpoints|parallel_codegen'`.
Inspect code that reads `features` as an array or consults `unsupported`,
`unsupported_details`, `stage`, `scheduler` or `c_interop_checkpoints`.
The last five fields have been removed. Select the report's
`commands` for command availability and the feature record for language
or tool support. Do not infer a scheduler policy from a feature status.

For example, replace a presence check such as
`enabled = "closures" in report["features"]` with a status and target check.
This example accepts only stable features by default.

~~~python
if report.get("schema_version") != "2.0":
    raise ValueError("Expected capability schema 2.0")
feature = report["features"].get("closures")
target = report["target_model"]["name"]
enabled = bool(feature and feature["status"] == "stable"
               and ("*" in feature["targets"] or target in feature["targets"]))
~~~

Closures are limited, so review the reported limits to decide whether a
specific use is valid. An entry can also describe an unsupported operation.
Check any listed dependencies before use. For native execution, require
the selected target to match the host.

There is no compiler diagnostic for an old reader. Its JSON decoder can
reject the new object or silently make the wrong decision. Refresh cached
reports, or key them by schema, toolchain and target. Test `agni capabilities --format json`
on the host and with `--target linux-arm64`. Verify that the reader accepts
`parallel_codegen` on both profiles and restricts `native_linking` to
a matching host. Check that it identifies `generators` as experimental
and rejects `optional_match`. Keep fixtures for old schemas if you still
support their tools.

## L0.4 — Remove frontend selection

Revision `edf5608f1` retired the experimental frontend. The compiler now uses
the C++ frontend for every command. This removes a bootstrap build and keeps
parsing and checking consistent across the compiler and editor. The last
version with the experimental frontend is tagged `frontend-cx-final` (`16a3fbaf5`).

### Find affected invocations

Run this search in each project, including scripts, CI jobs and editor settings.

~~~sh
rg -n --hidden -g '!.git' -- '--frontend|AGNI_FRONTEND\b|CRUX_FRONTEND(_CX)?\b|cruxc0|cxfront'
~~~

Check externally managed build commands and environment settings too. If a wrapper constructs
a compiler option dynamically, inspect the command it actually runs.

### Rewrite

Remove the entire `--frontend=...` option. This selector is no longer supported.
The compiler reports `E0005` for an unknown option. Also remove obsolete frontend
selectors from the environment and CMake configuration. Keep any separate
frontend thread-count settings. Build the `agni` target and remove custom steps
that copy the former frontend library or generated bridge header. No source
syntax edits are required.

### Verify

From the compiler checkout, put the new compiler on your path and run
`agni check examples/arithmetic.agni`. Expect exit code zero. Then rerun your project's normal
build and tests using the updated command or wrapper.

## L1.3 — Update diagnostic consumers

Through `05fae0052`, several error codes changed so tools can distinguish
unrelated failures. Run `rg -n 'E0102|E0204|E0902'` over diagnostic fixtures,
editor integrations and scripts. Use the [code mapping](../architecture/diagnostic-registry.md#migrating-diagnostic-consumers)
to update each case. For example, a builtin argument count test expecting
`E0102` should expect `E0127`. An ordinary type mismatch still reports
`E0102`. Avoid a global replacement. Run both fixtures with
`agni check path/to/main.agni --format json` and verify the codes.

## LC2 — Rename local modules under std

Revision `a0f6e94e7` reserved `std` for the shipped library. A local module
with that root reports `E0116` even on the entry file. Revision `9a7ef66f9`
extended the check to package aliases. Through `fc1ba0672` the compiler
binds [special roles](../architecture/std-provenance.md) to library
declarations. Naming a local type `Uninit` cannot suppress its cleanup.
If you need a library type, import that declaration. When renaming an
unrelated local type or module, check that its destructor runs exactly once.

Search your source tree with `rg -n 'module\s+std\s*(::|;)' -g '*.agni'`.
Rename the first component of a local declaration, for example from
`module std::widgets;` to `module app::widgets;`. Move imported sources to
match the new path and change their local imports. Leave imports of the
shipped library alone. A hand-written source plan that uses `std` as a
package ID or dependency alias reports `E0005`. Update the ID and its
references or choose a different alias.

Look for `std` keys under `[dependencies]` in `agni.toml`.
The package manager reports `PKG0004` for that alias. Rename it to a project
name such as `widgets`, change the matching imports and run `agni fetch` to
refresh the lockfile. A package named `std` can still run tests. Rename the
package if its `tests/*.agni` programs need to import it by name. Check the
entry file with `agni check FILE.agni` and rerun the package tests.

## L10.0 — Check async operation handoffs

Revision `500a1aefd` checks operation handoffs before and after polling.
The annotation changes continued through `0942fa32c`.
Earlier versions could send an operation holding a non-atomic reference count to
another thread. Search for `async fn`, `await`, `thread::start` and `thread::scope`
in application and library code.

An operation that accepts a `Shared<T>` argument now fails a `Transfer` bound at
handoff (E0863). For example, replace a worker closure that calls
`task::block_on(move op)` with `task::block_on(move op)` on the caller when the
operation needs to stay local. For a worker, pass transferable inputs instead.

An operation can also retain a local value that violates the markers promised
by its parameters (E0865). If the value is needed after suspension, change
`async fn total(): i32` to `@task::local async fn total(): i32` and run the operation
locally. An enclosing operation awaiting it must also permit a local child. When
the local only serves the current poll, end its scope before the next `await`.
For exclusive resources that can still transfer, use `@task::no_share` instead.
The asynchronous SQL drivers use this policy while holding a cursor, transport
or pooled connection. It never grants permission to move a thread-local value.
See [the working example](../manual/26-async.md#moving-an-operation-between-threads).

If a user annotation was spelled `@task::local` or `@task::no_share`, alias its
module before rebuilding. For example, use `import app::task as tags;` and
write `@tags::local` or `@tags::no_share`. The original spellings now select
compiler directives, even if the module is imported. Other annotations such
as `@task::Trace` keep their meaning.

Run `agni check FILE.agni` on the entry point and rebuild the application to check concrete
generic frames. Exercise local execution and every remaining worker handoff.

## L10.0b — Roll back linear values on cancellation

Revision `338d10d8a` introduced cancellation checks. Changes through
`8e8acdc7e` cover erased owners and concrete frame layouts.
Search for `linear struct`, `linear enum`, `async fn`, `gen fn`, `await` and
`yield`. Previously, dropping a suspended operation could silently abandon
a pending linear value. The compiler now reports E0208 if cancellation can
reach a linear value with no rollback destructor.

If the value can be finished early, change
`let t = open(); discard await next(); (move t).finish();` to
`let t = open(); (move t).finish(); discard await next();`.
Otherwise implement a synchronous `drop fn` that releases resources and
rolls back unfinished work. Keep the explicit success path. A by-value
argument needs rollback even if the first statement consumes it, because
the body might never run.

Search for `memory::forget` and `Uninit` too. A generated operation or generator
can own a linear local after the first poll or `next`, even with no arguments.
All generated frames keep their cleanup, including trivial frames, nested
owners and frames passed through generic helpers. Replace `memory::forget(move op)`
(E0102) with a scope that drops `op`. Replace a safe `Uninit.write` (E0830)
with an optional or another owner that drops its contents.

Check stored callbacks as well. Converting a closure to `own Fn`, `own FnMut`
or `own FnOnce` hides its captures. The same restrictions apply even if the
callback only captures an integer. For example, replace
`memory::forget(move callback)` with ordinary scope exit. To hand off work,
move the callback to its next owner. Borrowed callbacks and function pointers
keep their existing rules.

Check containers with a destructor, including lists of operations or stored
callbacks. Their type arguments keep the same cleanup restrictions even if
the allocation is behind a pointer. For a list of linear elements without
rollback, drain the list, consume each element and call `destroy_empty` before
awaiting. The compiler treats the list as potentially populated until then.

Check the entry point, rebuild each concrete generic call and exercise
dropping the operation before polling and after each pending poll. Check
that each live transaction rolls back exactly once and completed work
stays committed.

## L10.0b — Preserve linear arguments and hidden results

Search for generic consumers with `rg -n -g '*.agni' '<linear\s|fn\s+[^ (]+<|Result<|\bfails\b|new\s+fn\b'`.
Start with the body named by the diagnostic and follow its calls. These
repairs depend on who owns the value and who must see an error.

### Linear parameters and captures

Since `98aae0a4e`, a body admitting a linear argument must consume it on
each successful exit, even if current callers only pass integers. An empty
`fn pass<linear T>(x: T) {}` reports `E0208`. To forward ownership, use
`fn pass<linear T>(x: T): T { return x; }` and consume the returned value
at the caller. Use `return move x;` if supporting older compilers.

Revision `ca9ddd8bd` also rejects boxing a closure with a live linear
capture (`E0208`). If the callback runs immediately, replace the boxed
`new fn [move x] ...` with an unboxed `fn [move x] ...` and invoke it
on every successful path. If it must escape, redesign who holds the
linear value. A stored callback can be dropped without being called.
Check an actual linear argument and test both completion and rollback.
See [linear parameters](../architecture/linear-parameters.md).

### Results inside generic values

Revision `eb4250bbf` exposed lost results at generic calls. Checks through
`3bf981d8c` follow patterns, nested wrappers and associated types.
A helper `fn lose<T>(x: T) {}` still accepts `lose(1);`. Calling
`lose(read());` when `read()` returns a `Result` reports `E0301`. The old
check could miss the loss or report `E9000` during an instance recheck.

In a compatible fallible function, replace that call with
`let value = try read();` and use the value. Otherwise match both outcomes
or return the result to the caller. Use `discard read();` only when ignoring
failure is intentional. A consuming method that leaves `item: T?` behind
must handle a possible result even when one caller supplies `null`.
Check both plain and result-bearing instantiations. Exercise success and
failure and verify the error reaches its intended owner.
See [generic result obligations](../architecture/generic-result-obligations.md).

## L3.4 — Check each method's Copy bound

Changes starting at `afd57a84e` keep generic parameters scoped to their
declarations. A method can no longer inherit a sibling's `Copy` bound
by accident. Find shared receivers with `rg -n -g '*.agni' 'self:\s*&Self'`.
For `struct Box2<V> { v: V; }`, the unbounded
`fn Box2.get(self: &Self): V { return self.v; }` reports `E0205`.
If the method requires a copy, use
`fn Box2<V: Copy>.get(self: &Self): V { return self.v; }`.
If noncopyable values must work, return a borrow or take the owner by
value instead. Adding `move` cannot transfer a field through a shared
reference. Check both method declaration orders and exercise the intended
calls with a copyable type and an owning type. See [instance identity](../architecture/instance-identity.md).

## L10.11a — Add timers and wake support to custom reactors

Revision `3553e23f4` added deadlines to the reactor to avoid exhausting
Windows wait slots. Changes through `4932f0084` preserve wakes during mixed
waits. Run `rg -n -g '*.agni' '\bReactor\b'` and check each implementation,
including imports under another name. Programs using `OsReactor` directly
need no source changes. A custom implementation with only `register`
and `register_socket` reports `E0412`. Add both methods below and
import `std::time::instant::Instant` for the deadline.

- `register_timer(self: &mut Self, at: Instant, waker: Waker): Registration fails io::Error`
  schedules a single wake at or after a monotonic deadline. Dropping the registration
  cancels a pending wake, including from another thread. A stale registration must
  leave a later timer intact.
- `waker(self: &Self): Waker` returns a thread-safe handle that interrupts the current
  or next wait. Waking it after reactor shutdown must be safe. Cancellation uses it
  after marking the task ready.

Check the implementation with `agni check FILE.agni`. Run a pending `ctx.done()` through
the executor and cancel it from another thread. Then run it with just a deadline.
Both waits should finish without a polling loop. With `OsReactor`, `len()` now
counts pending timers, and cancellation alone takes no socket registration.
See [the design](../architecture/reactor-deadlines.md).

## L-DX.2 — Optional moves at return

No source changes are required. The [return rules](../architecture/return-moves.md) through
`343007053` implement revised LD-031 (2026-12-12). The return itself marks the
transfer of an owned noncopyable binding or field. Explicit `move` remains valid, including when
supporting earlier compilers that report `E0205` for an omitted return move.

To find candidates, run `rg -n -g '*.agni' 'return\s+(?:(?:ok|err)\(\s*)?move\s+'`. Review each
match in context. For example, a by-value receiver can return an owned field directly.

| Existing spelling | Optional spelling |
|---|---|
| `return move item;` | `return item;` |
| `return move self.field;` | `return self.field;` |
| `return ok(move item);` | `return ok(item);` |
| `return err(move failure);` | `return err(failure);` |

The same choice applies to a function or closure expression body and to the selected value of a
returned `if` or `match`. It stops at ordinary calls. Keep `return consume(move item);` when the
callee takes ownership. Only built-in `ok` and `err` pass return position to their payloads.
Leave moves in assignments, aggregate construction and ownership captures alone. The rules for
`discard`, conditions, scrutinees and block endings are unchanged.

Run `agni check FILE.agni` on the entry point and test each exit path. A conflicting loan or deferred read
still prevents a move. When returning one field, check that the remaining fields are dropped once
in the original order. See [Moves at calls and returns](../manual/05-ownership.md#moves-at-calls-and-returns).

## L3.7 — Expression closure results

Revision `ce55ff928` began inferring expression results. Changes through
`6e83b5346` preserve immediate context for borrowed callbacks.
Run `rg -n -g '*.agni' '\bfn\b.*=>'`. A closure such as
`fn(x: i32) => x * 2` now returns the expression's value. Previously the
missing result type made it a void closure. Code with a written result
type or a block body keeps its meaning.

Check callbacks that require a void result. If you intended to ignore an
ordinary value, write `fn(x: i32): void => x * 2` or use a block. If the
expression returns a `Result`, handle it in the callback or let the caller
handle it. A void annotation alone cannot discard a `Result`.

If the expression needs context, supply the result at the literal, for
example `fn(): i32 fails E => ok(42)`. Adding a type to a later call does
not affect the closure. Check the callback against its expected signature.
A mismatched function pointer can report `E0102`, an unsatisfied callback
bound `E0414` and an unhandled result `E0301`. Run each callback and verify
its return value or intended side effect. See [closure results](../architecture/closure-expression-results.md).

## L3.7 — Supply a value when a callback result is stored

Revisions `9b8f684ec` and `da0a961f1` diagnose `void` callback results
used as values. Run `rg -n -g '*.agni' 'FnOnce\(|\.start\(|fn\s*\(\)\s*\{'`.
If `make` saves its callback's result in a field `val: R;` of `Handle<R>`, then
`make(fn() {});` would require a field of type `void`. Look for `E0102`
on the callback or the call, with the field declaration as a related location.

When the caller needs a count, for example, use
`let h = make(fn(): i32 => 42);` and read `h.val`. For an operation that
only performs a side effect, choose an API that runs a void callback
without storing its result. A field of type `fn(): void` stores the
function itself and remains valid. Run both check and build on the
concrete call and verify the stored value or side effect.

## L3.7 — Use visible fields for typed SQL rows

Since `2c20516f7`, decoding a row into a record with hidden fields reports
`E0835` at the call, even for an empty result or an unpolled operation.
The decoder must be able to inspect every field. An unrelated use of
`meta::Record` can still accept the same type.

Run `rg -n -g '*.agni' '\b(query(_as|_one(_args)?)?|decode_row|next_as)\s*<'`.
Follow generic wrappers to the actual row type. For example, given a
SQLite connection and `let none: sql::SqlParam[0] = [];`, the call
`db.query_as<Account>("SELECT 1 AS id", &none)` cannot decode into
`struct Account { id: i64; }`. Define `struct AccountRow { pub id: i64; }`
and call `db.query_as<AccountRow>("SELECT 1 AS id", &none)`. Validate the
row before constructing a private domain object.

If *all* fields are deliberately available for reflection, import
`std::meta` and place `@meta::fields("all")` on the record instead.
This opt-in affects other reflection consumers too. Review each field
before widening access. Check and build every typed query, then test
the empty and populated cases and verify the decoded column values.

## L3.3 — Check borrowed results of capturing closures

Revision `e54cb63b6` fixes which inputs a capturing closure promises to
borrow from. The compiler previously counted a hidden capture argument as
the first user parameter. Revision `8642e56b0` also tracks borrowed results
and stores through generic `Fn`, `FnMut` and `FnOnce` bounds.

Search with `rg -n -g '*.agni' '\b(fn\s*(\[|\()|Fn(Mut|Once)?\s*\()'`.
Review closures that return references or values containing them. Include
closures whose result type comes from the surrounding call.

For example, with `k` in scope, this declaration can now report `E0204`.

~~~cx
let pick = fn(x: &i32, y: &i32): &i32 from y { discard k; return x; };
~~~

If the result should come from `x`, correct the contract and review callers.

~~~cx
let pick = fn(x: &i32, y: &i32): &i32 from x { discard k; return x; };
~~~

If the promise to callers was correct, return `y` instead. Use `from x, y`
when either parameter can supply the result. Both must then stay borrowed
through the result's last use, even on a path that returns only `x`.
To return a borrow of a captured local, pass it as a borrowed parameter
and name that input in the contract. The local must outlive the result.

A generic `F: Fn(&i32, &i32): &i32` bound omits the source clause. The
checker keeps both arguments borrowed even when a particular closure uses
only one. With `Fn(&mut T, T): T` and a borrow-carrying `T`, the result may
refer to a field of the destination itself. Use it before the destination
goes out of scope. A call can also store the second input in the first,
even if you discard the result.

For `E0202`, move the conflicting write after the result's last use. For
`E0204`, check the promised sources and keep their storage alive, or return
an owned value. The intended source requires human judgment. Check and
build the caller again. Test both choices of input and verify that a write
while the result is live still fails.

## L3.3 — Check code after a call with an empty borrow source

Since `76ca0f891`, named functions and closures can trigger diagnostics in
code the checker used to skip. For example, `fn label(x: &i32?): StringView
from x { return "none"; }` can return static text even for `label(null)`.
The next statement can run. The same applies to matching a returned
optional or enum with a borrowed payload.

Revision `7efcf153e` keeps the same checks active when a generic helper
forwards a value, including `id(move p)` and `id(f(null))`. Keep the explicit
move when passing a non-copyable local as an argument. Revision `f525274f2`
also covers a declared source such as `from p.x`. Check callers that pass
a record with an empty `x`, even if another field holds a live reference.

With `g(&p)` or a saved reference to `p`, the checker can also keep a
sibling field's borrow live until you finish using the result. For
example, if `p.y` holds `&c`, writing to `c` before the last use of the
result can report `E0202` even when `p.x` is empty. Move that write
after the last use if the order is right for the program.

Run `rg -n -g '*.agni' '\(\s*null\b|\bfrom\s+\w+'` and follow calls
that pass empty optionals or enum variants. Review any `E0202` or `E0204`
after the call, including on unrelated variables. For example, change
`let r = &a; discard label(null); a = 4; discard *r;` to
`let r = &a; discard label(null); discard *r; a = 4;` if the read should
see the old value. If it should see the new value, take the borrow after
the write. Rebuild and test the empty and populated cases.

## LC1 — Settle recursive generic instances before publishing capabilities

Revision `23763f138` settles recursive generic types first formed inside a
function body as a dependency group before running storage checks or publishing
traits. Previously, if `struct A<T> { next: own B<T>?; v: T; }` and
`struct B<T> { back: A<T>; }` were first instantiated in a body via `A<u8>`
rather than in a signature, `B<u8>` could read provisional traits from
unfinished `A<u8>`. That let `B<u8>` pass a `Copy` bound, skip `A<u8>`'s
destructor, omit `<linear X>` on generic wrappers, or bypass `Result` array
checks. The checker now rejects those copies and invalid containers, and runs
the destructor once.

Search for recursive generic definitions and their callers with
`rg -n -g '*.agni' ':\s*Copy\b|own\s+\w+<|\[\d+\]'`. Check mutually recursive
`struct`, `enum`, and tuple types instantiated in bodies rather than function
signatures.

For example, this code previously satisfied `Copy` when `A<u8>` was first
instantiated in `main`, and now reports `E0102`:

~~~cx
struct A<T> { next: own B<T>?; v: T; }
struct B<T> { back: A<T>; }
fn need<T: Copy>() {}

fn main() {
    let start: A<u8>? = null;
    need<B<u8>>();
}
~~~

To migrate:

- Borrow `B<u8>` as `&B<u8>` instead of requiring `T: Copy` when ownership stays
  with the caller. If `B<T>` only needs a non-owning pointer back to `A<T>`,
  change `back: A<T>;` to `back: A<T>*;` (and check pointer validity in
  `unsafe`).
- If `A<T>` holds a `linear` field and a generic wrapper `Box<X>` holds `B<u8>`,
  update the wrapper parameter to `<linear X>` (`E0126`).
- If `A<T>` holds a `Result<..., E>` field, replace fixed arrays such as
  `B<u8>[1]` (`E0301`) with `ArrayList<B<u8>>` or handle the `Result` before
  storing.

Run `agni check FILE.agni` and `agni build FILE.agni` with both `AGNI_STD_SNAPSHOT=on` and
`AGNI_STD_SNAPSHOT=off`. Verify that signature-first and body-first
instantiation orders produce the same diagnostics and that custom destructors
execute once on scope exit. See [capability derivation](../architecture/capability-derivation.md#instances-first-formed-after-signatures).

## L3.7 — Match conditional equality bounds against their operand types

Changes from `996be77e5` through `e99359f8d` enforce `Eq<Self>` for
`std::ops::Order` bounds and check each conditional `Eq` conformance against its
declared operand type. Previously, implementing `ops::Eq<i32>` on a type `P`
could satisfy an unqualified `ops::Eq` condition on `Box<T: ops::Eq>` or
`ops::Reverse<T>`. The checker now substitutes owner arguments and isolates each
conditional specialization's operand requirements.

Search conformances and generic bounds with
`rg -n -g '*.agni' '\bimpl\s+[^;]*\b(Eq|Order)\b|<[^>]*:\s*[^>]*(Eq|Order)\b'`.

For example, `P` below implements equality only against `i32`, not `Self`, so
`need<Box<P>>()` now reports `E0414` and `a < a` reports `E0102` (`Order requires Eq`):

~~~cx
import std::ops;
struct P impl ops::Eq<i32> { n: u32; }
fn P.eq(self: &Self, other: &i32): bool { return true; }
struct Box<T> impl ops::Order { v: T; }
Box<T: ops::Eq> impl ops::Eq;
fn Box<T: ops::Eq>.eq(self: &Self, other: &Self): bool { return true; }
fn Box.compare(self: &Self, other: &Self): ops::Ordering { return .equal; }
fn need<T: ops::Order>() {}

fn main() {
    need<Box<P>>();
    let a = Box<P> { v: P { n: 0 } };
    let r = a < a;
}
~~~

If `P` supports same-type equality, add `P impl ops::Eq;` and
`fn P.eq(self: &Self, other: &Self): bool`. If `Box<T>` also bridges a
cross-type equality operand without breaking `Order`, keep
`Box<T: ops::Eq> impl ops::Eq;` for `Order` and add a separate conditional
specialization `Box<T: ops::Eq<i32>> impl ops::Eq<i32>;` with
`fn Box<T: ops::Eq<i32>>.ops::Eq<i32>.eq(self: &Self, other: &i32): bool`.

Run `agni check FILE.agni` and `agni build FILE.agni` with `AGNI_STD_SNAPSHOT=on` and `off`, and
exercise both `==` and `<` on the affected generic instances. See
[equality in an ordering bound](../architecture/order-equality-bound.md).

## L3.3 — Check mutable return variants against the declared source field

Revision `43c61ddb9` checks mutable return variants against the specific field
named in a `from` clause rather than letting a mutable sibling field satisfy
an exclusive return path from a shared-only field.

Search field-projected return origins with `rg -n -g '*.agni' '\bfrom\s+\w+\.\w+'`.

For example, when `P` holds both a shared optional field and a mutable sibling,
returning `&mut u8?` from `p.x` now reports `E0204` ("exclusive input"):

~~~cx
ref struct P { x: &u8?; y: &mut u8; }
fn g(p: P): &mut u8? from p.x { return null; }
~~~

If the returned mutable loan comes from `y`, update the origin to `from p.y`
or `from p`. If `x` is the intended mutable source, change `x: &u8?` to
`x: &mut u8?`. If the return only needs shared access, change the return type to
`&u8?`.

Check callers with `agni check FILE.agni` on both empty and populated variants, and
verify that writing to the source target while the returned loan remains live
reports `E0202`.

## L6.6 — Move to a single Agni executable

Revision `e16da0495` introduced canonical Agni names during a transition that
still supported aliases. The current toolchain ships one `agni` executable.
Update build jobs, editor launch settings, packaging and cached installation
paths together. See the [naming reference](../architecture/agni-naming-sweep.md)
for the current paths and environment variables.

### Find outdated references

Search from each repository root. Include CI configuration, local build presets,
packaging lists, editor settings and scripts maintained outside the repository.

~~~sh
rg -n --hidden -g '!.git' '\b(agnic|crux|cruxc|crux-lsp|fmt-cx)\b|CRUX_[A-Z0-9_]+|\.cx\b'
~~~

Review each match in context. Preserve historical records, third-party names
and binary interface symbols. A source suffix change also affects manifest
entry paths, source plans, fixtures and file discovery.

### Update the installation and project files

1. Install a complete matching release. Point compiler and project settings at
   the same `bin/agni` or `bin/agni.exe`. Remove installer steps that copy a
   second compiler or formatter. Use `agni lsp` for the language server.
2. In each package or workspace, rename `crux.toml` to `agni.toml` and `crux.lock`
   to `agni.lock`. Rename formatter configuration to `agni-fmt.toml` and source
   files to use `.agni`. If both names exist, compare the files and reconcile
   local changes before renaming. Preserve locked versions and checksums.
3. Exclude `/.agni/` from version control and keep exclusions for old build
   trees while they exist. Let Agni create fresh build and compiler caches.
   Update `--manifest-path` and explicit output directories in automation.
4. Use current environment names such as `AGNI_DAEMON`, `AGNI_STD_CACHE` and
   `AGNI_COLOR`. Remove retired binary selectors. For CMake use the `agni`
   target. For source code examples use the `agni` fence language.

### Preserve the intended command

| Intent | Current invocation |
|---|---|
| Check one entry file | `agni check --format json src/main.agni` |
| Build one entry file with an explicit output | `agni build src/main.agni -o app` |
| Check the package with its features and dependencies | `agni check --manifest-path agni.toml --locked` |
| Build and run the package | `agni run` |
| Check formatting without writing files | `agni fmt --check` |
| Get command and target metadata | `agni capabilities --format json` |

For `check`, `build`, `run` and `doc`, passing a source file selects the standalone
compiler. Omit that operand to use the manifest. An options-only call such as
`agni check --format json` checks the package. For interactive help, run `agni ui`.
For logs and CI, run the desired command directly. See [terminal controls](../manual/02-toolchain.md#terminal-menu)
and [color settings](../manual/02-toolchain.md#color-and-diagnostics).

### Verify the migration

Run `agni --version` and `agni capabilities --format json`. From the package,
run `agni check --locked` and `agni test --locked`. Inspect any requested
lockfile changes before accepting them. After fetching the locked dependencies,
repeat with `--offline` to verify cache use. Check any standalone build separately
with the original file and options.

For source-level language migrations, preview `agni fix --migrate all` and review
the diff before adding `--apply`. This command works on a recognized Agni project.
Complete the project file renames first.

## LC4a — Enforce Transfer wrappers on HTTP ResponseBody callbacks and Mutex protection on MySqlConnector

Revision `8e1c23815` fixes cross-thread capability soundness in `std::http`
and `std::sql::mysql`:
- `ResponseBody` (`stdlib/std/http/message.agni`) previously declared
  `impl unsafe Transfer` despite holding bare `ChunkProducer` / `UpgradeCallback`
  closures without `+ Transfer`; its `.stream` and `.upgrade` payloads now hold
  `TransferChunkProducer` and `TransferUpgradeCallback`, and `H2SendUpgradeCb` /
  `H3DoneItem` no longer carry `impl unsafe Transfer`.
- `MySqlConnector` (`stdlib/std/sql/mysql/conn.agni`) previously asserted
  `impl unsafe Share` over a `CompressCodecBox?` (`Transfer + !Share`); it now
  extracts `compress_codec` into `codec: Mutex<CompressCodecBox?>`.
- `RawUpgradeAdapter` (`stdlib/std/http/websocket/transport.agni`) removes
  `impl unsafe Transfer` and restricts `from_ref` to `pub(pkg)`.

Search HTTP streaming/upgrade callers and unsafe adapter uses:

~~~sh
rg -n -g '*.agni' '\b(ChunkProducer|UpgradeCallback|ResponseBody\.(stream|upgrade)|RawUpgradeAdapter\.from_ref)\b'
~~~

Before (bare callback lacking `Transfer` inside `ResponseBody`):

~~~cx
let body = http::ResponseBody.stream {
    produce: new fn(buf: &mut ArrayList<u8>): ChunkPoll { return .done; },
};
~~~

After (using `TransferChunkProducer` / `TransferUpgradeCallback`):

~~~cx
let body = http::ResponseBody.stream {
    produce: TransferChunkProducer.new(fn(buf: &mut ArrayList<u8>): ChunkPoll { return .done; }),
};
~~~

To migrate:

- Wrap streaming response callbacks in `TransferChunkProducer.new(...)` (or use
  `Response.chunked_transfer`) and upgrade callbacks in
  `TransferUpgradeCallback.new(...)` (or `Response.upgrade_transfer`).
- Ensure closures passed to `TransferChunkProducer.new` /
  `TransferUpgradeCallback.new` satisfy `Transfer` (for example using
  `AtomicShared` rather than `!Transfer` `Shared` / local pointers).
- Use `.next(&mut buf)` / `.call(&mut stream, &ctx)` or `.into_producer()` /
  `.into_callback()` when invoking or unwrapping `Transfer*` wrappers.

Diagnostics: passing a non-`Transfer` closure to `TransferChunkProducer.new`
or `TransferUpgradeCallback.new` fails with `E0414` / `E0863`; calling `ResponseBody.stream`
with an unwrapped `ChunkProducer` fails type checking (`E0102`); external calls
to `RawUpgradeAdapter.from_ref` fail visibility checks (`E0111`).

Verify by checking and running HTTP/TLS/WebSocket streaming callers and
run the Python regression suite `tests/test_lc4a_containers.py`.

## L10.2 — Park default task::block_on and return ErrorKind.unsupported from blocking leaves

Revisions `90b5f32af` through `5659bcffc` replace `task::block_on`'s busy-spin
loop with OS futex parking, split explicit spinning and custom parking into
`block_on_spin` and `block_on_with`, and make reactor-dependent stdlib leaves
fail fast with `io::ErrorKind.unsupported` instead of blocking synchronously
inside `Operation.poll` when no reactor/timer is attached.

Search callers of `block_on` and no-reactor leaf operations:

~~~sh
rg -n -g '*.agni' '\b(task::block_on|block_on|timer::sleep|Watcher\.changed|SignalListener\.next|Child\.exited)\b'
~~~

Before (busy-polling loop without OS parking, or custom operation expecting spin):

~~~cx
// Old assumption: task::block_on polled continuously without waking `cx.waker()`,
// and `timer::sleep` or `TcpListener.readable` blocked inside `poll()` without a reactor.
let out = task::block_on(move op);
~~~

After (parked default executor, explicit spin/custom parker, and reactor errors):

~~~cx
// Standard tasks wake `cx.waker()` (or sleep on timers under `block_on`).
let out = task::block_on(move op);

// Intentional busy-polling or freestanding WFI/interrupt parking:
let spun = task::block_on_spin(move spin_op);
let embedded = task::block_on_with(&mut custom_park, move hw_op);
~~~

To migrate:

- Ensure any custom `Operation` run under `task::block_on` calls `cx.waker().wake()`
  (or registers a timer/reactor source) before returning `Poll.pending`; operations
  that never wake `cx.waker()` will park rather than busy-poll.
- Switch freestanding or intentional spin-loop callers to `task::block_on_spin`
  or `task::block_on_with(&mut parker, move op)` implementing `task::Park`.
- Handle `io::ErrorKind.unsupported` when polling `TcpListener.readable`,
  `TcpStream.readable`, `UdpSocket.readable`, `fs::watch::Watcher.changed`,
  `os::signal::SignalListener.next`, or `process::Child.exited` under a
  `task::Cx` without an attached `OsReactor` (and for `timer::sleep` under
  an isolated no-timer `Cx`).

Diagnostics: there is no compile-time error for a missing `wake()`, which will
stall `block_on`; reactor-less async leaves return `err(io::Error { kind: ErrorKind.unsupported, ... })`
at run time instead of blocking the executor thread.

Verify with `tests/test_l10_2_block_on.py` (confirming `<= 3` polls and `0 ms`
waiting-thread CPU on parked waits, plus `.unsupported` on no-reactor leaves).

## LD-035 — Consume linear BufWriter via recoverable finish or explicit abort

Revisions `bb898754a` and `9d045aef7` make `std::io::BufWriter<W>` a `linear`
struct (`D4.6` / `LD-035`) whose destructor (`drop fn BufWriter`) only clears
the buffer on error/cancellation rollback and never flushes implicitly. Normal
control-flow exits must consume every `BufWriter` explicitly via `.finish()`,
`.into_inner()`, or `.abort()`, while `finish()` / `into_inner()` fail with
`std::io::BufFinishError<W>` containing both `error: io::Error` and the
unconsumed `writer: BufWriter<W>` with its exact unwritten tail intact. `io::write_all`
now accepts `<linear ref W: Write>`.

Search all `BufWriter` constructions and `into_inner` / `flush` callers:

~~~sh
rg -n -g '*.agni' '\b(BufWriter|BufFinishError|into_inner)\b'
~~~

Before (relying on `drop` to flush silently or failing `into_inner` with `io::Error`):

~~~cx
var out = io::BufWriter.new(io::stdout());
try out.write_str("row\n");
let inner = try (move out).into_inner();
discard move inner;
~~~

After (consuming via recoverable `finish` / `into_inner` or explicit `abort`):

~~~cx
var out = io::BufWriter.new(io::stdout());
try out.write_str("row\n");
match (move out).finish() {
    ok(inner) => {
        // Call durability ops (e.g., sync_all) on `inner` if needed.
        discard move inner;
    },
    err(e) => {
        // Retry with `(move e).into_writer()`, or abandon without extra writes:
        return err((move e).abort());
    },
}
~~~

To migrate:

- On every normal exit (`return ok(...)`, falling off function end, or loop break),
  consume each live `BufWriter` with `(move bw).finish()`, `(move bw).into_inner()`,
  or `(move bw).abort()`.
- When handling `err(e)` from `finish()` / `into_inner()`, consume `BufFinishError<W>`
  either by calling `(move e).into_writer()` to inspect `e.error` and retry `(move w).finish()`,
  or `(move e).abort()` to discard buffered bytes without retrying writes and obtain `io::Error`.
- Do not rely on `try` error cleanup, `process::exit`, or async `await` cancellation
  to flush buffered bytes; rollback drops `held` without writing.

Diagnostics: leaving `BufWriter` or `BufFinishError` unconsumed on any normal
control-flow exit fails ownership checking with `E0208` ("a linear value is not
consumed before this exit"). Passing `&mut BufWriter` to custom generic helpers
lacking `<linear W>` reports `E0126`.

Verify with `tests/test_ld035_bufwriter.py` (partial short-write failure + exact
tail retry, zero-retry abort/error/cancel, and `E0208` rejections) and
`tests/test_manual.py` on `docs/manual/20-io.md`.

## L5.5 — Standard library naming sweep (`try_*`, allocators, `Duration`, iterators, `<Domain>Error`, `_to`)

Phase 5 (`L5.5`) aligns `stdlib/std/**` with canonical Agni naming rules across six categories:

1. **`try_` functions return `fails E` only.** Non-failing `try_*` functions were renamed, and `std::random::os::try_fill` / `OsRng.try_fill_bytes` now fail with `std::random::os::RandomError`:
   - Integer checked conversions: `*.try_to_*()` -> `*.checked_to_*()` (`T?`).
   - Disjoint mutable slice/list/store borrows: `try_get_two_mut` -> `checked_get_two_mut`.
   - Signal listener: `SignalListener.try_next()` -> `SignalListener.next_nonblocking()`.
   - Sync locks: `Mutex.try_lock()` -> `lock_if_free()`, `RwLock.{try_read, try_write}()` -> `{read_if_free, write_if_free}()`.
   - Test clock: `ManualClock.try_advance(span)` -> `checked_advance(span)`.
   - Async SQL cursor: `try_close_cursor_nowait()` -> `close_cursor_nowait()`.
   - OS CSPRNG: `os_rng::try_fill(buf)` / `rng.try_fill_bytes(buf)` changed from `bool` to `void fails RandomError`.
2. **Allocator & slot naming (`using` / `_in` / `spawn_slot`).**
   - Constructors/helpers: `SmallList.new_in` -> `SmallList.using`; `{FrozenList, FrozenMap, FrozenSet}.empty_in` -> `.using`; `FrozenList.*_alloc` -> `*_in`; `crypto::password::verify_in`, `crypto::saslprep::prepare_in`, and `string::unicode::try_normalize_in` gain `_in`.
   - Heap defaults added alongside `_in`: `fs::read_file(path)` / `fs::read_file_in(path, alloc)`, `Command.output()` / `Command.output_in(alloc)`, `utf16::to_wide_nul(bytes)` / `utf16::to_wide_nul_in(bytes, alloc)`, and `json::file::{load_reader, load_file}` / `{load_reader_in, load_file_in}`.
   - Non-allocator `_in` collision removed: `task::spawn_in` -> `task::spawn_slot`.
3. **Time parameters use `Duration`.**
   - `SetCookie.max_age(max_age: Duration)` (was `i64` seconds).
   - `http::h3::alt_svc_value(port: u16, max_age: Duration)` (was `u64` seconds).
   - `SqliteOptions.busy_timeout: Duration` (was `busy_timeout_ms: i32`) and `PoolConfig.sqlite_busy_timeout: Duration` (was `sqlite_busy_timeout_ms: i32`).
4. **Canonical iterator names.**
   - `hash_map::{Keys, Values, ValuesMut}` -> `{MapKeys, MapValues, MapValuesMut}`.
   - `frozen::{FrozenKeys, FrozenValues}` -> `{FrozenMapKeys, FrozenMapValues}`.
5. **Unique `<Domain>Error` names + `fmt::Describe` everywhere.**
   - Bare `Error` types renamed: `io::IoError`, `json::JsonError`, `compress::CompressError`, `crypto::CryptoError`, `crypto::saslprep::SaslprepError`, `net::quic::QuicError`.
   - Colliding error names disambiguated: `SqlUrlError`, `MySqlPacketError`, `TdsPacketError`, `ChannelSendError`, `ChannelTrySendError`, `ChannelTryRecvError`.
   - Every public stdlib error type now implements `fmt::Describe` (`"{err}"` interpolation and `.description()`).
6. **Non-allocating `_to` encoder variants.**
   - Added `base64::{encode_nopad_to, encode_url_to, encode_url_nopad_to}`, `pem::encode_to`, `csv::write_records_to`, and `xml::writer::write_to`.

Search for affected callsites and type names:

~~~sh
rg -n -g '*.agni' '\b(try_to_|try_get_two_mut|try_lock|try_read|try_write|try_advance|try_close_cursor_nowait|empty_in|new_in|spawn_in|busy_timeout_ms|sqlite_busy_timeout_ms|max_age_secs|FrozenKeys|FrozenValues|(io|json|compress|crypto|saslprep|quic)::Error)\b'
~~~

Before:

~~~cx
import std::io;
import std::sync::Mutex;
import std::http::cookie::SetCookie;
import sql_sqlite::SqliteOptions; // package sql-sqlite per L5.7
import std::random::os;

fn example(path: StringView, m: &Mutex<i32>, val: i64): u8 fails io::Error {
    var buf: u8[8] = [0; 8];
    if (!os::try_fill(&mut buf)) { return err(io::Error { kind: io::ErrorKind.other, code: 1 }); }
    let bytes = try std::fs::read_file(path, AllocRef.heap());
    if let g = m.try_lock() { ... }
    let byte = val.try_to_u8();
    let cookie = SetCookie.new("k", "v").max_age(60);
    var opts = SqliteOptions.default();
    opts.busy_timeout_ms = 2500;
    return ok(byte ?? 0);
}
~~~

After:

~~~cx
import std::io;
import std::sync::Mutex;
import std::http::cookie::SetCookie;
import sql_sqlite::SqliteOptions; // package sql-sqlite per L5.7
import std::random::os;
import std::time::Duration;

fn example(path: StringView, m: &Mutex<i32>, val: i64): u8 fails io::IoError {
    var buf: u8[8] = [0; 8];
    match os::try_fill(&mut buf) {
        ok() => {},
        err(_) => { return err(io::IoError { kind: io::ErrorKind.other, code: 1 }); },
    }
    let bytes = try std::fs::read_file(path);
    if let g = m.lock_if_free() { ... }
    let byte = val.checked_to_u8();
    let cookie = SetCookie.new("k", "v").max_age(Duration.from_secs(60));
    var opts = SqliteOptions.default();
    opts.busy_timeout = Duration.from_millis(2500);
    return ok(byte ?? 0);
}
~~~

Diagnostics after `L5.5`: callers referencing renamed symbols or bare `Error` types fail with `E0100` (unknown symbol/type); passing integer literals to `Duration` fields/params or failing to propagate `RandomError` from `os::try_fill` fails with `E0102` (type mismatch) or `E0120` (unhandled error).

Verify with `tests/test_l5_5_naming.py`, `tests/test_ld035_bufwriter.py`, `tests/test_l5_6_consolidation.py`, `tests/test_l5_1a_import_hygiene.py`, and `docs/std-index.md` (`ctest -R std-index`).

## L5.7 — Extracted SQL drivers, QUIC/H3, SMTP, and policy helpers to packages

Concrete SQL backends, `std::net::quic`, `std::http::h3`, `std::net::smtp`, `std::validate`, `std::jobs`, and `std::http::conditional` moved from `stdlib/std` into standalone first-party packages in `agni-packages/packages/` per [std-driver-extraction-l5-7.md](../architecture/std-driver-extraction-l5-7.md). Core `std::sql` (`conn`, `pool`, `async_sql`, `value`, `types`, `error`, `control`, `dialect`, `wire::{boxed,buf,driver,transport}`) and `std::http` (`client`, `server`, `h2`, `message`, `websocket`) remain in `std`.

Add the needed package path(s) under `[dependencies]` in `agni.toml` and update imports:

| Previous `std` Import | Package (`agni.toml`) | Replacement Import |
|---|---|---|
| `std::sql::sqlite` / `std::sys::vendor::sqlite` | `sql-sqlite` | `sql_sqlite` |
| `std::sql::odbc` | `sql-odbc` | `sql_odbc` |
| `std::sql::{pg,mysql,tds,wire::{cache,conn,secret,sqltext,url},async_sql::{pg,mysql,tds}}` | `sql-wire` | `sql_wire` (`sql_wire::pg`, `sql_wire::mysql`, `sql_wire::tds`, `sql_wire::wire::conn`, `sql_wire::async_sql`) |
| `std::sql::table` | `sql-table` | `sql_table` |
| `std::net::quic` / `std::sys::vendor::ngtcp2` | `quic` | `quic` |
| `std::http::h3` | `http3` | `http3` (`alt_svc_value` also remains in `std::http::message`) |
| `std::net::smtp` | `smtp` | `smtp` |
| `std::validate` | `validate` | `validate` |
| `std::jobs` | `jobs` | `jobs` |
| `std::http::conditional` | `http-conditional` | `http_conditional` |

Diagnostics after `L5.7`: code importing removed `std::*` driver/policy modules fails with `E0100` / missing module file until migrated to the package import. Verify with `tests/test_l5_7_driver_decoupling.py` and `ctest -R "std-index|l5-1a-import-hygiene|l5-1b-link-demand|l5-6-consolidation"`.

## L7.4, L7.7 & L-OWN.7 — Dynamic `FnOnce`, lazy `defer`, and union `from` default

1. **`&mut FnOnce(A): R [+ Transfer]` (`L7.4`).** Callers taking one-shot callbacks can now accept `&mut FnOnce` directly without unsafe closure-erasure helpers (`erase_borrowed_once` removed). Calling a moved/consumed `FnOnce` twice fails with `E0201`; dropping it unused cleans up captures automatically.
2. **General lazy `defer` (`L7.7`).** `defer stmt;` / `defer { ... }` now works across all lexical blocks (including loops, conditionals, and destructors) with exit-time evaluation. Control transfers (`return`/`break`/`continue`/`try` out of `defer`), `await` inside sync `defer` (use `defer await`), and unhandled `Result` values (`E0301`) remain rejected.
   - **Semantic change warning (eager to lazy evaluation):** previously, `defer call(x)` evaluated arguments immediately at registration time; `L7.7` evaluates the entire deferred statement or block at **block exit**. Mutating `x` after `defer` changes what runs at exit, and moving `x` before exit triggers `E0201` (or `E0202` if a conflicting borrow lives across exit). Snapshot an earlier value explicitly before registering `defer` when exit must see the pre-mutation value:

~~~cx
// Old assumption (eager): `defer log(n)` captured `n == 1` at registration.
// Under L7.7 (lazy): `defer log(n)` reads `n == 2` at scope exit; snapshot when needed:
var n = 1;
let saved = n;
defer log(saved); // prints 1 at exit
n = 2;
~~~

3. **Union `from` default (`L-OWN.7`).** Functions returning borrows with 2+ borrowed inputs default to the union of all borrowed inputs when `from` is omitted on `return` / `?`; redundant explicit full-union `from a, b` emits `W0933` (use `from x` or `from p.f` only when narrowing).

Verify with `ctest -R "l7-4-l7-7-fnonce-defer|l-own-7|borrow-harness"`.

## L-DX.3 & L-DX.6 — Opt-in derived `Eq`/`Hash`/`Order`, `own I`, and `std::any`

1. **Derived `Eq` / `Order` / `Hash` (`L-DX.3`).** `std::ops::{Eq, Order}` and `std::hash::Hash` provide `const for` default bodies on structs and enums (`struct Item impl ops::Eq;` / `enum Tag impl ops::Eq, ops::Order, hash::Hash;`). Unsatisfiable fields fail with `E0806` and external conformances over private fields fail with `E0111`; compiler-special-cased `std::hash`/`Flags` shortcuts are removed.
2. **Owned interface objects and `std::any` (`L-DX.6`).** Construct owned objects via `new T as own I` or `move x as own I` (`own I` drops once through its vtable drop slot and borrows as `&I`/`&mut I`). Runtime type erasure moves to `std::any::{Any, TransferAny}` with single-drop `downcast<T>()` / `try_downcast<T>()`. Passing non-`Transfer` `own I` / `Any` across threads fails with `E0863`.

Verify with `ctest -R "l-dx-3-derived-ops|l-dx-6-own-interface-any|std-index"`.

## L10.4–L10.8 — Pinning, async borrows, `async let`, `Group`, cancellation, and `defer await`

1. **`Operation.poll(pin self)` and `spawn_in(pin slot)` (`L10.4`).** Update custom `Operation` implementations from `fn poll(self: &mut Self, cx: &mut Cx)` to `fn poll(pin self: &mut Self, cx: &mut Cx)`. Prefer safe `exec.spawn_in(&mut task_slot)` with local `Task<O>` slots; `ArrayList<Task<O>>` callers use `unsafe exec.spawn_slot(&mut tasks[i])` paired with `unsafe tasks[i].take_slot()` (moving an already-pinned slot is `E0211`).
2. **Async borrows & guards (`L10.5`, `L10.9`).** Frame locals held across `await` no longer trigger `E0209` and run LIFO destructors/sync `defer` on completion and cancellation. Holding `@task::not_across_await` guards (`MutexGuard`, `RwLockReadGuard`, `RwLockWriteGuard`, `MainThread`) across `await` fails with `E0923`.
3. **Structured children, cancellation & async cleanup (`L10.6b`–`L10.8`).** Use `async let x = expr;` or `std::task::Group<ref O>` for scoped borrowing children, `Cx.scope` / `timeout` / `cancel_scope` / `shield` / `checkpoint` / `yield_now` for cooperative cancellation, and `defer await expr;` in `async fn` for graceful async cleanup (such as TLS `close_notify`). `task::block_on` parks on OS primitives instead of spinning.

Verify with `ctest -R "l10-2|l10-4|l10-5|l10-6|l10-7|l10-8|l10-9"`.

## LC5, LC7 & LC8 — Sealed contracts, `const fn` statics, and `InteriorMut` `Transfer`

1. **Sealed contracts & bounds (`LC5`).** Standard contracts (`Unique<T>`, `Region`, `StableList`, arena creation, `thread::scope`, `dylib`) use `@runtime::lang_item` provenance plus structural `NoDrop` and `Owned` generic bounds instead of module-name checks.
2. **`const fn` statics (`LC7`).** `static` items evaluate `const fn` constructors and constant aggregates directly via `const_eval`, eliminating compiler-hardcoded std constructor lists; runtime hooks use explicit `@runtime::hook(...)` and vendor C archives use `@link::vendor`.
3. **`InteriorMut<T>` concurrency rule (`LC8`).** `InteriorMut<T>` is now `Transfer` whenever `T: Transfer` (remaining `!Share`). Types that must stay thread-local (`MainThread<T>`, reactor local handles) declare `impl not Transfer` explicitly.

Verify with `ctest -R "lc5|lc7|lc8"`.

## L-OWN.5 & L-OWN.6 — Instance-level borrowedness, unified containers, and `Owned`

1. **Instance-level borrowedness (`L-OWN.5`).** Public types declaring literal borrowed fields still require `ref struct` / `ref enum`, while generic wrappers (`struct Box<ref T>`, `enum Wrap<ref T>`) and unified stdlib types (such as `BufReader<ref R>` instead of duplicate `BufReader`/`Reader` pairs) are checked per concrete instantiation: `Wrap<i32>` stays owned, whereas `Wrap<&i32>` carries its instance's loans and storage limits (`E0207`).
2. **`<ref T>` and `Owned` (`L-OWN.6`).** Generic parameters taking borrowed types declare `<ref T>` (rejecting borrowed arguments on plain `T` with `E0213`); APIs that require non-borrowed ownership across threads or heap storage constrain `<T: Owned>`.

Verify with `ctest -R "l-own-5|l-own-6"`.

## L-DX.7 & L7.2 — Exclusive `for` over views, `Iterator` defaults, and `Deref` / `DerefMut`

1. **Exclusive `for` loops & `Iterator` defaults (`L-DX.7`).** `for (x in view)` over `SliceMut<T>` (such as `xs.as_mut_slice()` or `&mut arr`) now binds `x: &mut T` directly without `&mut` wrapping at the loop header; shared `Slice<T>` / `T[N]` loops still bind `&T` and reject mutations (`E0104` / `E0202`). Types implementing `std::iter::Iterator` inherit generic combinator and consumer defaults (`map`, `filter`, `fold`, `any`, `all`, `find`, etc.) directly.
2. **`Deref` / `DerefMut` receiver & field lookup (`L7.2`).** Implementing `std::ops::Deref` (`DerefMut` with matching `Target` for `&mut`/field writes) forwards `.field` and `.method()` lookup when no outer member matches. There are no general implicit coercions and locks never auto-acquire; an outer member that shadows a deref member emits `W0936` (`shadow.deref-member`).

Verify with `ctest -R "l-dx-7|l7-2-deref|ergonomics-scenarios"`.

## L4.10 & L10.10 — Parallel body checking and async ergonomics

1. **Deterministic parallel body checking (`L4.10`).** `-j N` checks independent bodies concurrently in isolated `BodyResult` arenas with byte-identical output to `-j 1` (`AGNI_PARALLEL_BODIES=off` disables worker threads).
2. **Async interfaces, closures, boxed recursion, lending `Fn` (`L10.10`).** Lending `Fn` / `FnMut(): R from self` closures support sequential reuse; interfaces accept `async fn` requirements (static `H.m.Op` dispatch) alongside `async fn(...)` closures; recursive async functions use `std::task::erased::boxed(...)`; and `async fn main()` works without importing `std::task`.

Verify with `ctest -R "l4-10|l10-10"`.

## L10.9 — Reject lock guards across await

Revisions `aa08f632a` and `8ad16bb7c` introduce `@task::not_across_await` and enforce compile-time rejection (`E0923`, rule `async.not-across-await`) whenever a value of a marked type (or any wrapper containing one) remains live across an `await`, even if it is only dropped implicitly at scope exit after suspension and even in `@task::local` operations. Standard affected types are `MutexGuard`, `RwLockReadGuard`, `RwLockWriteGuard`, `MainThread` access tokens, and `InteriorMut` / lock-guard wrappers.

Search async functions holding lock guards or thread-local guards:

~~~sh
rg -n -g '*.agni' -U 'async\s+fn[\s\S]*(\.lock\(|\.read\(|\.write\(|MainThread)'
~~~

Before (`MutexGuard` held across `await` or dropped at end of block after `await`):

~~~cx
async fn update(m: &Mutex<i32>): i32 {
    let g = m.lock();
    let delta = await fetch_delta();
    return *g.get() + delta; // E0923: MutexGuard held across await
}
~~~

After (scope or drop the guard before `await`):

~~~cx
async fn update(m: &Mutex<i32>): i32 {
    var base: i32 = 0;
    {
        let g = m.lock();
        base = *g.get();
    }
    let delta = await fetch_delta();
    return base + delta;
}
~~~

To migrate:

- Copy the protected state out or finish mutating under an explicit inner `{ ... }` block (or `discard move guard;`) before the next `await`.
- For state that intentionally coordinates across suspension points without blocking an OS lock, use message channels or an async-aware lock.

Diagnostics: holding any `@task::not_across_await` value across `await` reports `E0923` (`async.not-across-await`).

Verify with `ctest -R l10-9-not-across-await` (`tests/test_l10_9_not_across_await.py`).

## LC3 — Capability opt-out and redundant unsafe

Revisions `fe9415c29`, `4d4af234c`, and `9333f7212` replace implicit phantom-field hacks and silent unsafe marker overrides with explicit negative capability declarations (`impl not Share`, `impl not Transfer`, `impl not ReloadSafe`, `impl not Copy`, `impl not Plain`) and strict checking of `impl unsafe` markers (`W0930` when redundant, `E0863` when missing a `/// SAFETY(<class>): ...` invariant).

Search capability markers and unsafe marker overrides:

~~~sh
rg -n -g '*.agni' '\bimpl\s+(unsafe\s+)?(Share|Transfer|ReloadSafe|Copy|Plain)\b|PhantomNot'
~~~

Before (phantom dummy fields or redundant `impl unsafe` without invariant):

~~~cx
struct Handle {
    fd: i32;
    _no_share: const u8*; // phantom field just to suppress Share
}

struct Wrapper impl unsafe Transfer {
    id: i32; // already Transfer
}
~~~

After (explicit negative opt-out and clean marker promises):

~~~cx
struct Handle impl not Share {
    fd: i32;
}

struct Wrapper {
    id: i32; // Share and Transfer inferred cleanly without redundant impl unsafe
}
~~~

To migrate:

- Replace dummy non-`Share`/`Transfer` sentinel fields with `impl not Share` or `impl not Transfer` on the type header (or `impl not Cap;` statement form).
- Remove `impl unsafe Share` / `impl unsafe Transfer` where fields already satisfy the marker (`W0930`, `capability.redundant-unsafe`).
- Keep `impl unsafe` only on raw-pointer or FFI-backed types that truly uphold cross-thread safety, and document the `///` invariant comment directly above the declaration (`E0863`).

Diagnostics: violating an opt-out under generic/thread bounds fails with `E0863` (`Share`/`Transfer`) or `E0864` (`ReloadSafe`); redundant unsafe markers emit `W0930`.

Verify with `ctest -R lc3-lc6` (`tests/test_lc3_lc6.py`).

## LC6 — Explicit public capability promises

Revisions `fe9415c29`, `4d4af234c`, and `9333f7212` require exported `pub` structs and enums that participate in `Copy` or `Plain` semantics to state their capability promise explicitly (`impl Copy`, `impl Plain`, or `impl Copy, Plain`), while private types continue structural inference and generic containers promise conditional conformance.

Search exported public value types lacking explicit `Copy` / `Plain` promises:

~~~sh
rg -n -g '*.agni' '^\s*pub\s+(struct|enum)\s+\w+'
~~~

Before (relying on implicit cross-module `Copy` / `Plain` inference for a `pub` type):

~~~cx
pub struct Point {
    pub x: f32;
    pub y: f32;
}

pub struct Boxed<T> {
    pub value: T;
}
~~~

After (explicit promise on `pub` nominal API types):

~~~cx
pub struct Point impl Copy, Plain {
    pub x: f32;
    pub y: f32;
}

pub struct Boxed<T> impl Copy, Plain {
    pub value: T; // Copy/Plain when T is Copy/Plain
}
~~~

To migrate:

- Add `impl Copy`, `impl Plain`, or `impl Copy, Plain` to `pub struct` and `pub enum` types intended to be copyable or byte-plain across module boundaries (`W0931` previews `pub` types missing explicit promises).
- Omit `impl Copy` / `impl Plain` on types that should remain move-only or keep layout non-`Plain` as part of their SemVer contract.

Diagnostics: declaring `impl Copy` or `impl Plain` when a field lacks the capability fails with `E0806` / `E0832`; `W0931` (`capability.pub-promise`) flags public types eligible for an explicit promise.

Verify with `ctest -R lc3-lc6` (`tests/test_lc3_lc6.py`).

## L7.12 — Surface keyword consolidation

Revisions `0e2b7b592` and `4ebee29a5` replace legacy surface spellings (`pub(std)` -> `pub(pkg)`, `inline` / `noinline` modifiers -> `@codegen::inline` / `@codegen::noinline`, unreserve `public`, `spawn`, and `tasks`, and remove the requirement to import `std::iter` for `gen fn` or `std::memory` for `size_of` / `align_of` / `offset_of`).

Search deprecated visibility modifiers and inlining keywords:

~~~sh
rg -n -g '*.agni' '\b(pub\(std\)|public|inline|noinline)\b'
~~~

Before:

~~~cx
pub(std) inline fn helper(): i32 {
    let public = 1; // rejected when reserved
    return public;
}
~~~

After:

~~~cx
pub(pkg) @codegen::inline fn helper(): i32 {
    let public = 1; // identifier allowed
    return public;
}
~~~

To migrate:

- Replace `pub(std)` with `pub(pkg)` (or apply `agni fix --migrate L7.12 --apply`).
- Replace declaration-level `inline fn` / `noinline fn` modifiers with `@codegen::inline` / `@codegen::noinline` (note: putting both modifier and annotation emits `E0803`).
- Replace mistaken `public fn` / `public struct` keywords with `pub`; `public`, `spawn`, and `tasks` are now ordinary identifiers.

Diagnostics: `pub(std)`, `public <decl>`, and bare `inline`/`noinline` modifiers report `E0003` with machine-applicable `L7.12` fix-its.

Verify with `ctest -R l7-12-surface` (`tests/test_l7_12_surface.py`).

## L7.10 — Callable `fails` signatures and closure bound hygiene

Revisions `a3082ed18`, `7d57ae884`, `69cb4d7d6`, and `ff5a4c5b5` add `fails E` syntax to function pointer types and `Fn` / `FnMut` / `FnOnce` call interfaces (`fn(A): T fails E`, `Fn(A): T fails E`), introduce closure bound hygiene lints (`W0934` over-constrained bound, `W0935` redundant `ref` on `Fn`/`FnMut`/`FnOnce`), and update `ArrayList.retain`, `ArrayList.try_retain`, and `ArrayList.sort_by` callback bounds.

Search redundant `Result<T, E>` callback spellings and over-constrained closure bounds:

~~~sh
rg -n -g '*.agni' '\b(ref\s+\w+\s*:\s*Fn(Mut|Once)?|Fn(Mut|Once)?\([^)]*\):\s*Result<)'
~~~

Before:

~~~cx
fn apply<ref F: Fn(i32): Result<i32, IoError>>(f: &mut F, x: i32): i32 fails IoError {
    return ok(try f(x));
}
~~~

After:

~~~cx
fn apply<F: Fn(i32): i32 fails IoError>(f: &F, x: i32): i32 fails IoError {
    return ok(try f(x));
}
~~~

To migrate:

- Write `: T fails E` (or `: void fails E`) directly on `fn(...)`, `Fn(...)`, `FnMut(...)`, and `FnOnce(...)` bounds and callback types; parenthesize inner fallible return types when an outer factory also fails (`fn(): (fn(): i32 fails Inner) fails Outer`).
- Remove redundant `ref` on `Fn`/`FnMut`/`FnOnce` bounds (`W0935`, unless combined with `+ Transfer` for scoped threads where `ref` keeps borrowed captures valid).
- Relax `Fn` -> `FnMut` or `FnMut` -> `FnOnce` where callers only need weaker call guarantees (`W0934`).

Diagnostics: incompatible error types on callable calls or assignments fail with `E0102` / `E0302`; `--lint` emits `W0934` and `W0935`.

Verify with `ctest -R "l7-10-callable-hygiene|l7-10-callable-fails"`.

## L5.6 — Consolidate stream traits and remove wrapper boilerplate

Revision `09e52ddf8` unifies buffered stream and flush interfaces (`std::io::stream::{BufRead, Flush}`, with `File impl Flush`), removes redundant wrapper types (`SqlCancel`, `AsyncIoResult`, `AsyncTlsResult`, `cancel_handle`), and deduplicates hex/base64 helpers into `std::encoding::{hex, base64}`.

Search removed wrapper types and legacy helper names:

~~~sh
rg -n -g '*.agni' '\b(SqlCancel|AsyncIoResult|AsyncTlsResult|cancel_handle|hex_nibble|base64_encode_bytes)\b'
~~~

Before:

~~~cx
// Old custom wrapper / duplicate helper:
let res: AsyncIoResult<usize> = await stream.read(&mut buf);
let cancel = SqlCancel.new();
~~~

After:

~~~cx
import std::context::CancelSource;
import std::io::Flush;

let n = try await stream.read(&mut buf);
try file.flush();
let src = CancelSource.new(); // replaces SqlCancel
~~~

To migrate:

- Replace `SqlCancel` and `cancel_handle` with `std::context::{CancelSource, Context}`.
- Replace `AsyncIoResult` / `AsyncTlsResult` with `T fails IoError` / `std::io::stream::BufRead` and `Flush`.
- Use `std::encoding::{hex, base64}` instead of local duplicate hex/base64 helper routines.

Diagnostics: removed wrapper names fail symbol resolution with `E0100`.

Verify with `ctest -R l5-6-consolidation` (`tests/test_l5_6_consolidation.py`).

## L7.1 — Standardize `StringView` `Eq`, `Order`, and `Hash` conformances

Revisions `af9e6f286` and `6b87717eb` make `StringView` conform directly to `std::ops::Eq`, `std::ops::Order`, and `std::hash::Hash`, removing the need for custom comparison helpers (`same_sv`, manual byte loops, or wrapper keys).

Search manual `StringView` comparison helpers and byte-by-byte equality loops:

~~~sh
rg -n -g '*.agni' '\b(same_sv|sv_eq|eq_sv|cmp_sv)\b'
~~~

Before:

~~~cx
fn matches_key(a: StringView, b: StringView): bool {
    return a.len() == b.len() && a.as_bytes() == b.as_bytes();
}
~~~

After:

~~~cx
fn matches_key(a: StringView, b: StringView): bool => a == b;

// Ordering and HashMap<StringView, V> work directly too:
let sorted = a < b;
let ord = a.cmp(&b);
~~~

To migrate:

- Replace manual `StringView` equality/ordering helpers with `==`, `!=`, `<`, `<=`, `>`, `>=`, and `.cmp(...)`.
- Use `StringView` directly as `HashMap` / `HashSet` keys where lifetime borrows permit, instead of custom wrapper structs.

Verify with `ctest -R stringview-eq` (`tests/test_stringview_eq.py`).

## L7.5 — Sealed `Result` methods and cause-preserving adapters

Revision `d778d1f58` equips `Result<T, E>` with zero-allocation cause-preserving adapters (`map_err`, `or_err`, `ok`, `err`, `is_ok`, `is_err`, `unwrap_or`, `unwrap_or_else`) so error conversions preserve the underlying cause without noisy boilerplate `match` blocks.

Search manual `Result` conversion `match` blocks that discard the error payload:

~~~sh
rg -n -g '*.agni' -U 'match\s+[^\{]+\{\s*ok\([^)]+\)\s*=>\s*ok\([^)]+\)\s*,\s*err\(_\)\s*=>'
~~~

Before (boilerplate `match` discarding original cause or unwrapping manually):

~~~cx
fn open_cfg(path: StringView): Config fails ConfigError {
    let raw = match fs::read_to_string(path) {
        ok(s) => move s,
        err(_) => { return err(ConfigError.read_failed); },
    };
    return parse_cfg(raw.as_view());
}
~~~

After (cause-preserving `map_err` or `.unwrap_or` / `.ok()` adapters):

~~~cx
fn open_cfg(path: StringView): Config fails ConfigError {
    let raw = try fs::read_to_string(path).map_err(fn(e: io::IoError): ConfigError {
        return .io { cause: e };
    });
    return parse_cfg(raw.as_view());
}
~~~

To migrate:

- Replace boilerplate `match r { ok(v) => ok(v), err(e) => err(convert(e)) }` with `try expr.map_err(...)` (or `.or_err(const_err)` when mapping any error to a unit variant).
- Replace `match r { ok(v) => v, err(_) => fallback }` with `r.unwrap_or(fallback)` / `r.unwrap_or_else(fn(e) { ... })`, and use `.ok()` / `.err()` for optional projections.

Verify with `ctest -R l7-5-result-adapters` (`tests/test_l7_5_result_adapters.py`).

## L10.3 — Rename `task::Context` to `task::Cx` and split `std::task::waker`

Revision `b240238d7` renames `std::task::Context` to `std::task::Cx` (disambiguating it from `std::context::Context` cancellation scopes) and moves `Waker`, `RawWaker`, and `WakerVtable` into `std::task::waker` (with backward-compatible re-exports through `std::task`).

Search old `task::Context` poll signatures and direct waker imports:

~~~sh
rg -n -g '*.agni' '\b(std::task::Context|task::Context)\b'
~~~

Before:

~~~cx
import std::task;
import std::task::Context;

fn MyOp.poll(pin self: &mut Self, cx: &mut Context): task::Poll<i32> {
    cx.waker().wake();
    return .ready { value: 1 };
}
~~~

After:

~~~cx
import std::task;
import std::task::Cx;
import std::task::waker::Waker;

fn MyOp.poll(pin self: &mut Self, cx: &mut Cx): task::Poll<i32> {
    cx.waker().wake();
    return .ready { value: 1 };
}
~~~

To migrate:

- Replace `std::task::Context` / `task::Context` in `Operation.poll` signatures and imports with `std::task::Cx` / `task::Cx`.
- Import custom waker building blocks (`Waker`, `WakerVtable`, `RawWaker`) from `std::task::waker` (distinct from `std::context::Context` used for cancellation/deadlines).

Diagnostics: keeping `std::task::Context` fails resolution with `E0100` (or `E0413` on mismatched `Operation.poll` signatures).

Verify with `ctest -R l10-3-task-cx` (`tests/test_l10_3_task_cx.py`).

## AS-03a — Replace `gen fn` and `yield` with `std::iter::Iterator`

Experimental `gen fn` and `yield` syntax has been retired (`E0901`). Express lazy sequences by implementing `std::iter::Iterator` on a plain struct (state in fields, unpinned `&mut self` in `next()`).

Search for generator definitions:

~~~sh
rg -n -g '*.agni' '\bgen\s+fn\b|\byield\b'
~~~

Before:

~~~agni
import std::iter;

gen fn countdown(from: u32): u32 {
    var n = from;
    while (n > 0) {
        yield n;
        n -= 1;
    }
}
~~~

After:

~~~agni
import std::iter;

struct Countdown impl iter::Iterator {
    n: u32;
}

type Countdown.Item = u32;

fn Countdown.next(self: &mut Self): u32? {
    if (self.n == 0) {
        return null;
    }
    let cur = self.n;
    self.n -= 1;
    return cur;
}
~~~

## Q4 — Choosing the number of SQL records

This is a pre-1.0 source and behavior change. For a synchronous call where an empty result
was expected, rename the method before upgrading the compiler and packages together.
The method name determines how to handle an empty result, even when type inference
would accept both forms.

| Expected rows | Record operation | Zero | One | Two or more |
|---|---|---|---|---|
| Zero or one | `query_opt<T>` | `ok(null)` | Present record | `multiple_rows` |
| Exactly one | `query_one<T>` | `not_found` | Record | `multiple_rows` |
| Any number | `query<T>` | Empty list | One-element list | All records |

For example, a missing preferences row can still mean “use the defaults”.

```diff
- let prefs = try conn.query_one_args<Preferences>(sql, &id);
+ let prefs = try conn.query_opt_args<Preferences>(sql, &id);
```

Apply the same change to synchronous statements, transactions, savepoints and pooled
connections. Keep the arguments, placeholders and fallback logic. Use `query_opt_named`
for the previous optional `query_one_named` operations. At the wire and direct SQLite
layers, move optional `query_one_as` calls to `query_opt_as`, keeping the `_args`
suffix where available. Leave required async and Warp calls alone. Warp `.opt()`
and `.one()` already use these meanings. Primary-key `find` remains optional.

A record with a nullable column still counts as a row. Replacing a record projection
with `scalar_opt` can lose the distinction between a missing record and a SQL `NULL`.
The optional path propagates driver, decoding and duplicate-row errors.

To downgrade, restore callers alongside the earlier compiler, standard library
and package sources. On the old synchronous API, replace optional calls with the old
`query_one` spelling and explicitly handle `null` as `not_found` at required sites.

## AS-06 — Unified `std::sql` vocabulary and `SliceMut` / `ArrayList` methods

`std::sql` removed all `*_sv` methods (`exec_sv`, `query_rows_sv`, `scalar_sv`, `cursor_sv`) and `<ref S: Text>` SQL generics in favor of `StringView` + `Slice<SqlParam>` on `exec`, `query_rows`, `query`, `query_one`, `scalar`, `scalar_opt`, and `cursor`. On `Connection`, `prepare(sql)` takes only the SQL text. Pass the parameter slice when executing the statement. For a parameterless async call, use `exec_args(sql)` or `scalar_args<T>(sql)`. Keep an existing synchronous `Slice<SqlParam>` as the second argument to `exec` or `query_rows`. `params`-based `*_args` (`exec_args`, `query_rows_args`, `query_args`, etc.) remain supported.

`std::slice` and `std::collection` removed 19 duplicate free-function wrappers (`slice::eq`, `slice::starts_with`, `slice::ends_with`, `slice::eq_ignore_ascii_case`, `slice::contains_ignore_ascii_case`, `slice::find`, `slice::swap`, `slice::split_first_mut`, `slice::split_last_mut`, `slice::split_at_mut`, `slice::get_two_mut`, `slice::checked_get_two_mut`, `slice::copy_from`, `slice::fill`, `slice::sort_unstable_by`, `slice::select_nth_unstable_by`, `slice::try_sort_by_in`, `collection::extend_from_slice`, `collection::try_extend_from_slice`); call the `Slice`, `SliceMut`, and `ArrayList` methods directly (`slice::split_first`, `slice::split_at`, `slice::copy_within`, and `slice::empty` remain free functions).

Search affected callers:

~~~sh
rg -n -g '*.agni' '\.(exec|query_rows|scalar|cursor)_sv\b|\b(slice::(eq|starts_with|ends_with|eq_ignore_ascii_case|contains_ignore_ascii_case|find|swap|split_first_mut|split_last_mut|split_at_mut|get_two_mut|checked_get_two_mut|copy_from|fill|sort_unstable_by|select_nth_unstable_by|try_sort_by_in)|collection::(try_)?extend_from_slice)\b'
~~~

Before:

~~~agni
import std::collection;
import std::slice;

let rows = try db.query_rows_sv("SELECT id FROM items", &bindings);
var xs = ArrayList<i32>.new();
collection::extend_from_slice(&mut xs, &arr);
slice::swap<i32>(&mut arr, 0, 1);
let halves = slice::split_at_mut<i32>(&mut arr, 1);
~~~

After:

~~~agni
import std::collection::ArrayList;
import std::slice;

let rows = try db.query_rows("SELECT id FROM items", &bindings);
var xs = ArrayList<i32>.new();
xs.extend_from_slice(&arr);
(&mut arr[..]).swap(0, 1);
let halves = (&mut arr[..]).split_at_mut(1);
~~~

Removed SQL methods and free functions can produce `E0100` (unknown function) or `E0102` (unknown method or wrong argument count).

## AS-07 — Replace empty zero-length array slices with `std::slice::empty<T>()`

Use `std::slice::empty<T>()` (aligned non-null dangling pointer, zero length, zero heap allocation, valid for both owned `T` and borrowed `ref T` elements like `StringView`) instead of declaring dummy `T[0] = []` arrays.

Before:

~~~agni
let empty_params: SqlParam[0] = [];
let rows = try db.query_rows("SELECT 1", &empty_params);
~~~

After:

~~~agni
import std::slice;

let rows = try db.query_rows("SELECT 1", slice::empty());
let empty_sv = slice::empty<StringView>();
~~~

## AS-08 — Use `StringView` for read-only text parameters

Read-only stdlib text APIs (`std::string::unicode`, `std::encoding::{base32, escape}`, `std::crypto::saslprep`) now take `StringView` instead of `<ref S: Text>`. Contextual `&String` and `&mut String` to `StringView` coercions apply automatically at call sites.

Before:

~~~agni
let owned = String.from("hello");
let ok_nfc = unicode::is_nfc(owned.view());
let escaped = escape::escape_text(owned.view());
~~~

After:

~~~agni
let owned = String.from("hello");
let ok_nfc = unicode::is_nfc(&owned);
let escaped = escape::escape_text(&owned);
~~~

## AS-04 / AS-05 — Separate `W0928` / `W0938` / `W0939` lints and selective `agni fix`

`W0928` now reports only **discarded error payloads** (`err(_)` or unused `_`-prefixed error bindings without an intentionality comment; no auto-fix). Needless `discard` on non-result, non-linear, non-move-drop, non-borrow expressions moved to **`W0938`** (`machine_applicable` fix removes `discard`). Redundant `move` in return position (`return move x;` where `return x;` already moves) is **`W0939`** (`machine_applicable` fix removes `move`).

Apply safe mechanical fixes across source and tests selectively:

~~~sh
agni fix --code W0938,W0939 --test
~~~

Before (`W0938` + `W0939` + unannotated `W0928`):

~~~agni
fn build(x: String): String {
    discard (1 + 2);          // W0938
    return move x;            // W0939
}
let n = match may_fail() {
    ok(v) => v,
    err(_) => 0,              // W0928
};
~~~

After:

~~~agni
fn build(x: String): String {
    let _sum = 1 + 2; // intentional or remove unused statement
    return x;
}
let n = match may_fail() {
    ok(v) => v,
    err(_) => 0, // intentional: fallback to 0 on error
};
~~~
