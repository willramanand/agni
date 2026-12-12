# Storage of generic callback results

> Status — implemented. Reviewed at `89336185a`.

## Problem

A function can call a callback for its effects. A `void` result needs no
storage. An ordinary struct field needs a value, even when only an inner
generic function creates the struct.

```crux
struct Handle<T> { val: T; }
fn make<R, F: FnOnce(): R>(f: F): Handle<R> { return Handle<R> { val: f() }; }
fn wrap<R, F: FnOnce(): R>(f: F) { let t = make<R, F>(move f); }
fn main() { wrap(fn() {}); }
```

Checking the signature of `wrap` alone misses the invalid field. Building
used to discover it during substitution and point only to `val`. A direct
call to `make` already reports E0102 at the callback.

## Decision

Keep the direct signature check. Infer a value requirement for each
affected parameter when checking the generic definition. An ordinary
struct field whose type is the parameter requires a value. A pointer to
the parameter, a function returning it, an unused type argument and an
enum success payload impose no such requirement.

Instantiating a struct or enum resolves the type of each field again.
An optional, array, reference or owning pointer needs a value as its
payload. Tuple elements, function parameters and the error side of a
result also need values. Check each position separately. For example,
`T*?` remains valid for `void` because the optional stores a pointer.
The direct check and the wrapper check share the reason for each
rejection.

Use the same position checks on resolved function signatures, local
types and arguments passed to other generic functions. A local
`let p: R? = null;` needs a value type for `R` even if the callback
never runs. Report the declaration or forwarding call as the related
location. A bare `R` in a local binding remains valid for `void`.

Check nested type arguments even when their enclosing type has no
fields. Constructing `Tag<Handle<R>>` also constructs `Handle<R>`.
Constructing `Tag<R>` alone never creates a handle. A field declaration
such as `packet: Packet<R>*` also checks the written argument to
`Packet` when the enclosing type is instantiated.

Use the checker's generic call edges to propagate each restriction from
the callee's parameter back to callers. Each slot becomes restricted at
most once, even in a recursive call cycle. Resolve ties in declaration
order. A wrapper inherits the originating field's location. Check
concrete calls that bind `void` against these requirements, including
when rechecking an edited function. Identify the callback through its
result parameter. If several arguments share that parameter, or none
produces it, report the call as a whole.

Publish the required slots in the module interface before the next
importer's summary lookup. The location stays out of the fingerprint
so whitespace edits preserve it. Snapshot version 12 stores the source
location, its reason and a reference to its defining unit. The reader rejects
older snapshots. Callers read the published restriction without
inspecting a provider's body or instantiating a generic function.

## Verification

Compare normal and forced checks and builds for the example, a local
struct literal, imported forwarding functions, recursion and explicit
specializations. Verify caller, bound and field spans. Exercise non-storing
callbacks with a `void` result and the storing path with a value result.
Check that edits and repeated builds preserve the diagnosis.
