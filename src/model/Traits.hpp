#pragma once

#include "language/LangItems.hpp"

namespace Agni
{

struct TypeTraits
{
    bool m_Copyable = true, m_Cleanup = false;
    bool m_Destructor = false;
    bool m_Enumeration = false;
    bool m_Results = false;
    // R4c c5: a generic struct / enum instance over type parameters (check-only
    // shape).
    bool m_Parametric = false;
    // H2.3c (spec 15 Raw memory rule 8): a `std::memory::Uninit<T>` instance:
    // never dropped (no cleanup whatever T holds) and never Linear (D589).
    bool m_NeverDrops = false;
    // GE.1b (spec 12 Atomics rule 6): `interior_root` = a
    // `std::memory::InteriorMut<T>` instance; `interior` = the value holds one
    // (root or any field / payload, settled with the traits).
    bool m_InteriorRoot = false;
    bool m_Interior = false;
    // R4b b6 (spec 6 Borrowed structs): a `ref struct` (marker, set at
    // declaration) holds the loans of its borrowed fields; `mutable_borrows` =
    // some field holds an exclusive one.
    bool m_Borrows = false;
    bool m_MutableBorrows = false;
    // DF.3b K20 (D763): some field's drop may read the loans it holds
    // (`Type::drop_reads_loans`); settled with the traits, so a value drops its
    // loans without an own destructor.
    bool m_LoanDrop = false;
    // DF.4a (spec 9 Linear, D-DF1): `linear_root` = the value itself is a
    // must-consume obligation (a `linear struct`, or an instance whose `<linear
    // T>` argument is linear, D869); `linear` = the value holds one (root or any
    // field / payload, settled with the traits).
    bool m_LinearRoot = false;
    bool m_Linear = false;
    // RF2.d.6 F-044 (D1092): a `drop fn` struct holds a linear value through an
    // optional field and so stays non-linear (`linear` false); `released_linear`
    // marks it (and what holds it) so a no-drop sink (`memory::forget`, a safe
    // `Uninit.write`) refuses it like a linear value.
    bool m_ReleasedLinear = false;
    // LC1: unified markers, layout Plain and zero-validity settled alongside
    // storage traits.
    bool m_Share = true;
    bool m_Transfer = true;
    bool m_ReloadSafe = true;
    bool m_Plain = false;
    bool m_ZeroValid = false;
    bool m_Fixed = false;
    // Set only by the declaration pass for a bound literal role, and preserved
    // across verified std snapshot hydration for every resolved use.
    LiteralRole m_Literal = LiteralRole::None;
};

} // namespace Agni
