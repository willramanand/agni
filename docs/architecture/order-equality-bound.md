# Equality in an ordering bound

> Status — implemented. Reviewed at `89336185a`.

Section 11 requires a type with `std::ops::Order` to implement equality
with itself. A generic function can rely on that requirement even when the
caller spells only `T: ops::Order`. Scenario s06 previously failed with E0102
on the comparison inside the generic function.

Resolve the shipped declarations by identity after checking the written
bounds. Supply the default `Eq` bound when `Order` is present. Keep one
copy if the author wrote both bounds. An explicit `Eq<Other>` would
require two specializations of the same bound, which generic parameter
lists already reject. A concrete type may still implement both.

Keep the original written list for diagnostics and the editor. The
resolved list supplies the same obligations to calls, projections,
conditional conformances and method lookup. Instantiating an ordered
generic must check equality with the same type. Concrete comparisons
also require this form of equality. A user interface named `Order` has
no such implication.

When a template implements `Eq<T>` or `Eq<Cell<T>>`, substitute its
instance arguments into the declared operand before comparing it with
the required type. A conditional conformance may use a bounded method
only when its head supplies the same interface and operand as each
added method bound. For example, a condition on `Order` supplies the
default `Eq` but cannot cover a method requiring `Eq<i32>`.

The conditional head retains the operand types of every bound. A
condition on `Eq` tests same-type equality even if the head does not
also mention `Order`. A condition on `Eq<i32>` tests equality against
`i32`. Snapshot version 13 stores the conformance and its conditions
in one entry so partial loading cannot drop a condition while keeping
its conformance. Each specialization has its own head. If a template
implements `Eq` unconditionally and `Eq<i32>` conditionally, failing
the latter condition does not remove the former implementation.
The public interface fingerprint records both written and resolved
operands so an edit to a bound invalidates callers. A user module can
add a specialization for its own operand to a shipped type. That
specialization stays out of the shared standard library snapshot.

Exercise scalar and record instances, explicit and imported bounds,
forwarding to equality helpers and conditional conformances. Check
that missing or unrelated equality, user lookalikes and floats cannot
gain ordering. Compare ordinary checking, forced instance checks and
native execution with the standard library snapshot on and off.
