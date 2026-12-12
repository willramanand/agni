# Calls through shared interface references

> Status — implemented. Reviewed at `89336185a`.

Iterating over a `Slice<&Shape>` yields a shared reference to each interface
reference. A call `x.area()` on that element should behave as `(*x).area()`.
In scenario s07 the explicit form succeeds, but the shorter form produces
E0102 while inferring the type of the right side of an addition.

The checked method call already reads the inner interface reference once.
Method result hints must look up that same interface method before the
checker tries ordinary methods. Both a dotted name and an expression used
as a receiver need this lookup. Keep the existing checked expression and
borrow analysis. Do not convert ordinary arguments or change which receivers
allow mutation.

Test the loop and a receiver with a side effect against explicit
dereferencing. Check static dispatch through a bounded type and a concrete
type too. Reject mutation through shared receivers, non-object-safe calls
and escaping loans. The owned interface in the original negative scenario
still needs a separate language feature.
