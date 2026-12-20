#pragma once

#include <string_view>

#include "model/Type.hpp"

namespace Agni
{

// H2.2a: the pointer methods that need a sized pointee (GEP element / size_of
// divisor); a `void*` receiver is E0102 (D653), also after a generic instance
// substitutes `T = void`.
inline auto PointerArithmeticMethod(std::string_view name) -> bool
{
    return name == "add" || name == "sub" || name == "offset" || name == "wrapping_add" || name == "wrapping_sub" ||
           name == "wrapping_offset" || name == "diff";
}
// D665: `p.read*` copies the pointee out with no loan, so a pointee holding a
// borrow
// (`&T`, `&mut T`, a view, StringView, or an optional / result / array of one)
// is E0102: the copy would be a reference with no lifetime tie. Struct fields
// and generic type arguments never hold borrows (no `ref struct` yet, E0204),
// so the element chain is the whole walk; generic fns are re-checked per
// instance (codegen/instances.cpp clone).
inline auto PointerReadMethod(std::string_view name) -> bool
{
    return name == "read" || name == "read_unaligned" || name == "read_volatile";
}
// A raw pointer is never a borrow (H2.1a): its pointee is not lifetime-tracked.
// One walk: a 4000-deep alias array costs O(depth), not O(depth^2) (no
// contains_borrow() per level).
inline auto StoresBorrow(const Type& type) -> bool
{
    if (type.Pointer())
    {
        return false;
    }
    return type.Reference() || type.RefStruct() || (type.m_Element && StoresBorrow(*type.m_Element)) ||
           (type.m_Error && StoresBorrow(*type.m_Error));
}
// D776: a result whose only borrows are shared ref struct values (`StringView`,
// `StringView?`, a Result of one): with no borrowed input it can only hold
// static loans (text literals), so it needs no borrow source. Slice 2c (D780):
// keyed on the ref struct, not the StringView name. RF1.c (D1029): a shared
// reference whose referent holds no loans (`Slice<u8>`, `&T`) too; the borrow
// checker (verify_return) admits only static-text loans in it.
inline auto StaticTextResult(const Type& type) -> bool
{
    if ((type.m_Form == Type::Form::Named && type.RefStruct() && !type.m_Traits->m_MutableBorrows) ||
        !type.ContainsBorrow() ||
        (type.m_Form == Type::Form::SharedReference && type.m_Element &&
         (type.m_Element->m_Form == Type::Form::Array && type.m_Element->m_Length == Type::k_Unsized
              ? StaticTextResult(*type.m_Element->m_Element)
              : !type.m_Element->ContainsBorrow())))
    {
        return true;
    }
    if (type.m_Form != Type::Form::Optional && type.m_Form != Type::Form::Result)
    {
        return false;
    }
    return type.m_Element && StaticTextResult(*type.m_Element) && (!type.m_Error || StaticTextResult(*type.m_Error));
}

} // namespace Agni
