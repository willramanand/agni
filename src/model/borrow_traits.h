#ifndef AGNI_SRC_MODEL_BORROW_TRAITS_H_
#define AGNI_SRC_MODEL_BORROW_TRAITS_H_

#include <string_view>

#include "model/type.h"

namespace Agni {

// H2.2a: the pointer methods that need a sized pointee (GEP element / size_of
// divisor); a `void*` receiver is E0102 (D653), also after a generic instance
// substitutes `T = void`.
inline bool pointer_arithmetic_method(std::string_view name) {
  return name == "add" || name == "sub" || name == "offset" ||
         name == "wrapping_add" || name == "wrapping_sub" ||
         name == "wrapping_offset" || name == "diff";
}
// D665: `p.read*` copies the pointee out with no loan, so a pointee holding a
// borrow
// (`&T`, `&mut T`, a view, StringView, or an optional / result / array of one)
// is E0102: the copy would be a reference with no lifetime tie. Struct fields
// and generic type arguments never hold borrows (no `ref struct` yet, E0204),
// so the element chain is the whole walk; generic fns are re-checked per
// instance (codegen/instances.cpp clone).
inline bool pointer_read_method(std::string_view name) {
  return name == "read" || name == "read_unaligned" || name == "read_volatile";
}
// A raw pointer is never a borrow (H2.1a): its pointee is not lifetime-tracked.
// One walk: a 4000-deep alias array costs O(depth), not O(depth^2) (no
// contains_borrow() per level).
inline bool stores_borrow(const Type& type) {
  if (type.pointer()) {
    return false;
  }
  return type.reference() || type.ref_struct() ||
         (type.element && stores_borrow(*type.element)) ||
         (type.error && stores_borrow(*type.error));
}
// D776: a result whose only borrows are shared ref struct values (`StringView`,
// `StringView?`, a Result of one): with no borrowed input it can only hold
// static loans (text literals), so it needs no borrow source. Slice 2c (D780):
// keyed on the ref struct, not the StringView name. RF1.c (D1029): a shared
// reference whose referent holds no loans (`Slice<u8>`, `&T`) too; the borrow
// checker (verify_return) admits only static-text loans in it.
inline bool static_text_result(const Type& type) {
  if ((type.form == Type::Named && type.ref_struct() &&
       !type.traits->mutable_borrows) ||
      !type.contains_borrow() ||
      (type.form == Type::SharedReference && type.element &&
       (type.element->form == Type::Array &&
                type.element->length == Type::unsized
            ? static_text_result(*type.element->element)
            : !type.element->contains_borrow()))) {
    return true;
  }
  if (type.form != Type::Optional && type.form != Type::Result) {
    return false;
  }
  return type.element && static_text_result(*type.element) &&
         (!type.error || static_text_result(*type.error));
}

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_BORROW_TRAITS_H_
