// One row defines the Type::Form, its StorageRule (for Copy/Cleanup fast path),
// and its CapLeafRule (for full Caps queries).
// Order is part of the std snapshot format. Keep Tuple last until the decoder changes.
// References include slices.
AGNI_CAPABILITY(Named, Nominal, Nominal)
AGNI_CAPABILITY(Optional, Element, Optional)
AGNI_CAPABILITY(SharedReference, Copy, SharedRef)
AGNI_CAPABILITY(MutableReference, Exclusive, MutRef)
AGNI_CAPABILITY(Owner, Owner, Owner)
AGNI_CAPABILITY(Result, Both, Result)
AGNI_CAPABILITY(Array, Element, Array)
// R4c c3 (D114, D115): a generic fn's type parameter inside its own signature / body: a
// leaf named after the parameter, opaque (not copyable, no cleanup) until bounds say more.
AGNI_CAPABILITY(Parameter, Parameter, Parameter)
// H2.1a (history.md#raw-memory Types): `T*` / `const T*` raw pointers; `element` = pointee.
// Copyable, no cleanup, never a borrow (raw pointers are not lifetime-tracked).
AGNI_CAPABILITY(Pointer, Copy, RawPointer)
AGNI_CAPABILITY(ConstPointer, Copy, RawPointer)
// R4d d1 (spec 11 Object safety): the referent of an interface reference `&I` /
// `&mut I`; `name` = the interface's canonical `module.Name`. Unsized: only ever the
// element of a reference (a fat `{data, vtable}` pair, interface_reference()).
AGNI_CAPABILITY(Interface, Copy, Interface)
// R4d d2 (spec 11 Function pointers): `fn(A, B): R`, a thin copyable code pointer;
// `params` = the parameter types, `element` = the result (`void` when none written).
// `name` spells the whole signature, so equality is by name.
AGNI_CAPABILITY(FnPointer, Copy, FnPointer)
// L2.1 (D633): parsed `(A, B, ...)` tuple type (`params` = elements);
// resolve_type_shape lowers it to a canonical structural Named tuple struct.
AGNI_CAPABILITY(Tuple, Copy, Tuple)
