#include "sema/body/borrowed_results.h"

#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/types/facts.h"
#include "source/Span.hpp"

namespace Agni {

// R4b b7 (D745): whether a type holds a reference to reference-containing
// storage (`&R`, R a ref struct) anywhere. Two-level loans are supported only
// at the top level.
bool ReferencesBorrowing(const Type& t) {
  if (t.pointer() || t.fn_pointer()) {
    return false;
  }
  if (t.reference() && t.element && t.element->contains_borrow()) {
    return true;
  }
  return (t.element && ReferencesBorrowing(*t.element)) ||
         (t.error && ReferencesBorrowing(*t.error));
}
bool IsDeferredParamRefResult(const Function& f) {
  return !f.generics.empty() && !f.poisoned && !f.builtin &&
         f.result.reference() && f.result.element &&
         f.result.element->form == Type::Parameter &&
         f.result.element->borrow_parameter() &&
         !ReferencesBorrowing(*f.result.element);
}
void ValidateInstantiatedBorrowResult(const Program& program, Source& s,
                                      Span span, const Function& f,
                                      const Type& made) {
  const auto role = program.contract_role(f);
  const bool sealed_empty_slice = role == ContractRole::StaticEmptySlice &&
                                  made.form == Type::SharedReference &&
                                  made.slice() && made.element &&
                                  !made.element->contains_mutable_borrow();
  const bool sealed = role == ContractRole::FreshLoan ||
                      role == ContractRole::CarriedView || sealed_empty_slice ||
                      (program.builtin_family(f) == BuiltinFamily::Meta &&
                       f.name.starts_with("Field."));
  if (sealed) {
    return;
  }
  const bool allowed_shared_carrier =
      made.form == Type::SharedReference && made.element->form == Type::Named &&
      made.element->ref_struct() && !TupleStructure(program, *made.element);
  if (ReferencesBorrowing(made) && !allowed_shared_carrier) {
    RecordThreadStop(
        s, diagnostic_rules::make_diagnostic(
               s, diagnostic_rules::nested_result, span,
               "only a top-level shared reference to a ref struct or ref enum "
               "can be returned",
               "declare-result",
               "The checker cannot track nested loans in this result. Return "
               "the borrowed record by value or a direct shared reference with "
               "only shared loans.",
               {},
               {{"contract", diagnostic_rules::signature(f),
                 "this call returns a reference carrying other loans"}}));
    return;
  }
  if (allowed_shared_carrier && made.element->contains_mutable_borrow()) {
    RecordThreadStop(
        s, diagnostic_rules::make_diagnostic(
               s, diagnostic_rules::mutable_carrier, span,
               "a returned shared reference to a ref struct or ref enum cannot "
               "carry mutable borrows yet",
               "declare-result",
               "The checker cannot preserve exclusive access through a shared "
               "result. Return a shared view of just the data the caller "
               "needs.",
               {},
               {{"contract", diagnostic_rules::signature(f),
                 "the referenced result type contains a mutable borrow"}}));
    return;
  }
}

}  // namespace Agni
