#ifndef AGNI_SRC_MODEL_TRAITS_H_
#define AGNI_SRC_MODEL_TRAITS_H_

#include "language/LangItems.hpp"

namespace Agni {

struct TypeTraits {
  bool copyable = true, cleanup = false;
  bool destructor = false;
  bool enumeration = false;
  bool results = false;
  // R4c c5: a generic struct / enum instance over type parameters (check-only
  // shape).
  bool parametric = false;
  // H2.3c (spec 15 Raw memory rule 8): a `std::memory::Uninit<T>` instance:
  // never dropped (no cleanup whatever T holds) and never Linear (D589).
  bool never_drops = false;
  // GE.1b (spec 12 Atomics rule 6): `interior_root` = a
  // `std::memory::InteriorMut<T>` instance; `interior` = the value holds one
  // (root or any field / payload, settled with the traits).
  bool interior_root = false;
  bool interior = false;
  // R4b b6 (spec 6 Borrowed structs): a `ref struct` (marker, set at
  // declaration) holds the loans of its borrowed fields; `mutable_borrows` =
  // some field holds an exclusive one.
  bool borrows = false;
  bool mutable_borrows = false;
  // DF.3b K20 (D763): some field's drop may read the loans it holds
  // (`Type::drop_reads_loans`); settled with the traits, so a value drops its
  // loans without an own destructor.
  bool loan_drop = false;
  // DF.4a (spec 9 Linear, D-DF1): `linear_root` = the value itself is a
  // must-consume obligation (a `linear struct`, or an instance whose `<linear
  // T>` argument is linear, D869); `linear` = the value holds one (root or any
  // field / payload, settled with the traits).
  bool linear_root = false;
  bool linear = false;
  // RF2.d.6 F-044 (D1092): a `drop fn` struct holds a linear value through an
  // optional field and so stays non-linear (`linear` false); `released_linear`
  // marks it (and what holds it) so a no-drop sink (`memory::forget`, a safe
  // `Uninit.write`) refuses it like a linear value.
  bool released_linear = false;
  // LC1: unified markers, layout Plain and zero-validity settled alongside
  // storage traits.
  bool share = true;
  bool transfer = true;
  bool reload_safe = true;
  bool plain = false;
  bool zero_valid = false;
  bool fixed = false;
  // Set only by the declaration pass for a bound literal role, and preserved
  // across verified std snapshot hydration for every resolved use.
  LiteralRole literal = LiteralRole::None;
};

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_TRAITS_H_
