#include "sema/body/BorrowedResults.hpp"

#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/types/Facts.hpp"
#include "source/Span.hpp"

namespace Agni {

// R4b b7 (D745): whether a type holds a reference to reference-containing
// storage (`&R`, R a ref struct) anywhere. Two-level loans are supported only
// at the top level.
bool ReferencesBorrowing(const Type& t) {
  if (t.Pointer() || t.FnPointer()) {
    return false;
  }
  if (t.Reference() && t.m_Element && t.m_Element->ContainsBorrow()) {
    return true;
  }
  return (t.m_Element && ReferencesBorrowing(*t.m_Element)) ||
         (t.m_Error && ReferencesBorrowing(*t.m_Error));
}
bool IsDeferredParamRefResult(const Function& f) {
  return !f.m_Generics.empty() && !f.m_Poisoned && !f.m_Builtin &&
         f.m_Result.Reference() && f.m_Result.m_Element &&
         f.m_Result.m_Element->m_Form == Type::Form::Parameter &&
         f.m_Result.m_Element->BorrowParameter() &&
         !ReferencesBorrowing(*f.m_Result.m_Element);
}
void ValidateInstantiatedBorrowResult(const Program& program, Source& s,
                                      Span span, const Function& f,
                                      const Type& made) {
  const auto role = program.ContractRole(f);
  const bool sealed_empty_slice = role == ContractRole::StaticEmptySlice &&
                                  made.m_Form == Type::Form::SharedReference &&
                                  made.Slice() && made.m_Element &&
                                  !made.m_Element->ContainsMutableBorrow();
  const bool sealed = role == ContractRole::FreshLoan ||
                      role == ContractRole::CarriedView || sealed_empty_slice ||
                      (program.BuiltinFamily(f) == BuiltinFamily::Meta &&
                       f.m_Name.starts_with("Field."));
  if (sealed) {
    return;
  }
  const bool allowed_shared_carrier =
      made.m_Form == Type::Form::SharedReference && made.m_Element->m_Form == Type::Form::Named &&
      made.m_Element->RefStruct() && !TupleStructure(program, *made.m_Element);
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
  if (allowed_shared_carrier && made.m_Element->ContainsMutableBorrow()) {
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
