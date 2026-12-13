# Language migration guide

Revision IDs refer to the compiler repository. Run searches from your project
root. They locate candidates for review and may miss aliases, multiline code
and calls through wrappers. Check the entry point, rebuild and run your tests
with the same compiler revision. Keep both successful and failing cases.

## L2.3 — Read feature records in capability reports

Compiler revision `4e752f1ad` replaces two conflicting feature lists with
[capability schema 2.0](../architecture/feature-inventory.md). This change
affects consumers of `clynxc capabilities` (formerly schema 0.1) and
`clynx capabilities` (formerly 1.0), including both Crux command aliases.
Build and diagnostic reports keep their own version numbers.

Search integration code and stored reports with
`rg -n 'capabilities|unsupported_details|c_interop_checkpoints|parallel_codegen'`.
Inspect code that reads `features` as an array or consults `unsupported`,
`unsupported_details`, `stage`, `scheduler` or `c_interop_checkpoints`.
The last five fields have been removed. Select the reporting binary's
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
reports, or key them by schema, toolchain and target. Test both commands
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
rg -n --hidden -g '!.git' -- '--frontend|CLYNX_FRONTEND\b|CRUX_FRONTEND(_CX)?\b|cruxc0|cxfront'
~~~

Check externally managed build commands and environment settings too. If a wrapper constructs
a compiler option dynamically, inspect the command it actually runs.

### Rewrite

Remove the entire `--frontend=cxx`, `--frontend=crux` or `--frontend=clynx` argument.
For example, replace `cruxc check examples/arithmetic.cx --frontend=clynx` with
`cruxc check examples/arithmetic.cx`. The old invocation reports
`E0005: unknown option '--frontend=clynx'`. The same rule applies to the `clynxc` alias.

Remove the ignored `CLYNX_FRONTEND` and `CRUX_FRONTEND` variables and the obsolete
`CRUX_FRONTEND_CX` CMake option. Leave the separate frontend thread-count settings alone.
Build `cruxc` directly in place of `cruxc0` or `cxfront-lib`. Remove any custom steps that
copy the private `cxfront` library or generated bridge header. No source syntax edits are required.

### Verify

From the compiler checkout, put the new compiler on your path and run
`cruxc check examples/arithmetic.cx`. Expect exit code zero. Then rerun your project's normal
build and tests using the updated command or wrapper.

## L1.3 — Update diagnostic consumers

Through `05fae0052`, several error codes changed so tools can distinguish
unrelated failures. Run `rg -n 'E0102|E0204|E0902'` over diagnostic fixtures,
editor integrations and scripts. Use the [code mapping](../architecture/diagnostic-registry.md#migrating-diagnostic-consumers)
to update each case. For example, a builtin argument count test expecting
`E0102` should expect `E0127`. An ordinary type mismatch still reports
`E0102`. Avoid a global replacement. Run both fixtures with
`cruxc check path/to/main.cx --format json` and verify the codes.

## LC2 — Rename local modules under std

Revision `a0f6e94e7` reserved `std` for the shipped library. A local module
with that root reports `E0116` even on the entry file. Revision `9a7ef66f9`
extended the check to package aliases. Through `fc1ba0672` the compiler
binds [special roles](../architecture/std-provenance.md) to library
declarations. Naming a local type `Uninit` cannot suppress its cleanup.
If you need a library type, import that declaration. When renaming an
unrelated local type or module, check that its destructor runs exactly once.

Search your source tree with `rg -n 'module\s+std\s*(::|;)' -g '*.cx'`.
Rename the first component of a local declaration, for example from
`module std::widgets;` to `module app::widgets;`. Move imported sources to
match the new path and change their local imports. Leave imports of the
shipped library alone. A hand-written source plan that uses `std` as a
package ID or dependency alias reports `E0005`. Update the ID and its
references or choose a different alias.

Look for `std` keys under `[dependencies]` in `clynx.toml` or `crux.toml`.
The package manager reports `PKG0004` for that alias. Rename it to a project
name such as `widgets`, change the matching imports and run `clynx fetch` to
refresh the lockfile. A package named `std` can still run tests. Rename the
package if its `tests/*.cx` programs need to import it by name. Check the
entry file with `cruxc check` and rerun the package tests.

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

Run `cruxc check` on the entry point and rebuild the application to check concrete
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

Search for generic consumers with `rg -n -g '*.cx' '<linear\s|fn\s+[^ (]+<|Result<|\bfails\b|new\s+fn\b'`.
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
by accident. Find shared receivers with `rg -n -g '*.cx' 'self:\s*&Self'`.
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
waits. Run `rg -n -g '*.cx' '\bReactor\b'` and check each implementation,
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

Check the implementation with `cruxc check`. Run a pending `ctx.done()` through
the executor and cancel it from another thread. Then run it with just a deadline.
Both waits should finish without a polling loop. With `OsReactor`, `len()` now
counts pending timers, and cancellation alone takes no socket registration.
See [the design](../architecture/reactor-deadlines.md).

## L-DX.2 — Optional moves at return

No source changes are required. The [return rules](../architecture/return-moves.md) through
`343007053` implement revised LD-031 (2026-12-12). The return itself marks the
transfer of an owned noncopyable binding or field. Explicit `move` remains valid, including when
supporting earlier compilers that report `E0205` for an omitted return move.

To find candidates, run `rg -n -g '*.cx' 'return\s+(?:(?:ok|err)\(\s*)?move\s+'`. Review each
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

Run `cruxc check` on the entry point and test each exit path. A conflicting loan or deferred read
still prevents a move. When returning one field, check that the remaining fields are dropped once
in the original order. See [Moves at calls and returns](../manual/05-ownership.md#moves-at-calls-and-returns).

## L3.7 — Expression closure results

Revision `ce55ff928` began inferring expression results. Changes through
`6e83b5346` preserve immediate context for borrowed callbacks.
Run `rg -n -g '*.cx' '\bfn\b.*=>'`. A closure such as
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
used as values. Run `rg -n -g '*.cx' 'FnOnce\(|\.start\(|fn\s*\(\)\s*\{'`.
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

Run `rg -n -g '*.cx' '\b(query(_as|_one(_args)?)?|decode_row|next_as)\s*<'`.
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

Search with `rg -n -g '*.cx' '\b(fn\s*(\[|\()|Fn(Mut|Once)?\s*\()'`.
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

Run `rg -n -g '*.cx' '\(\s*null\b|\bfrom\s+\w+'` and follow calls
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
`rg -n -g '*.cx' ':\s*Copy\b|own\s+\w+<|\[\d+\]'`. Check mutually recursive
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

Run `cruxc check` and `cruxc build` with both `CLYNX_STD_SNAPSHOT=on` and
`CLYNX_STD_SNAPSHOT=off`. Verify that signature-first and body-first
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
`rg -n -g '*.cx' '\bimpl\s+[^;]*\b(Eq|Order)\b|<[^>]*:\s*[^>]*(Eq|Order)\b'`.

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

Run `cruxc check` and `cruxc build` with `CLYNX_STD_SNAPSHOT=on` and `off`, and
exercise both `==` and `<` on the affected generic instances. See
[equality in an ordering bound](../architecture/order-equality-bound.md).

## L3.3 — Check mutable return variants against the declared source field

Revision `43c61ddb9` checks mutable return variants against the specific field
named in a `from` clause rather than letting a mutable sibling field satisfy
an exclusive return path from a shared-only field.

Search field-projected return origins with `rg -n -g '*.cx' '\bfrom\s+\w+\.\w+'`.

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

Check callers with `cruxc check` on both empty and populated variants, and
verify that writing to the source target while the returned loan remains live
reports `E0202`.
