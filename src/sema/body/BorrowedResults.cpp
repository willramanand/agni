#include "sema/body/BorrowedResults.hpp"

#include "DiagnosticRules.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/types/Facts.hpp"
#include "source/Span.hpp"

namespace Agni
{

// R4b b7 (D745): whether a type holds a reference to reference-containing
// storage (`&R`, R a ref struct) anywhere. Two-level loans are supported only
// at the top level.
auto ReferencesBorrowing(const Type& t) -> bool
{
    if (t.Pointer() || t.FnPointer())
    {
        return false;
    }
    if (t.Reference() && t.m_Element && t.m_Element->ContainsBorrow())
    {
        return true;
    }
    if (t.IsTupleType())
    {
        for (const auto& elem : *t.m_Params)
        {
            if (ReferencesBorrowing(elem))
            {
                return true;
            }
        }
    }
    return (t.m_Element && ReferencesBorrowing(*t.m_Element)) || (t.m_Error && ReferencesBorrowing(*t.m_Error));
}
auto IsDeferredParamRefResult(const Function& f) -> bool
{
    return !f.m_Generics.empty() && !f.m_Poisoned && !f.m_Builtin && f.m_Result.Reference() && f.m_Result.m_Element &&
           f.m_Result.m_Element->m_Form == Type::Form::Parameter && f.m_Result.m_Element->BorrowParameter() &&
           !ReferencesBorrowing(*f.m_Result.m_Element);
}
void ValidateInstantiatedBorrowResult(const Program& program, Source& s, Span span, const Function& f, const Type& made)
{
    const auto k_Role = program.ContractRole(f);
    const bool k_SealedEmptySlice = k_Role == ContractRole::StaticEmptySlice &&
                                    made.m_Form == Type::Form::SharedReference && made.Slice() && made.m_Element &&
                                    !made.m_Element->ContainsMutableBorrow();
    const bool k_Sealed = k_Role == ContractRole::FreshLoan || k_Role == ContractRole::CarriedView ||
                          k_SealedEmptySlice ||
                          (program.BuiltinFamily(f) == BuiltinFamily::Meta && f.m_Name.starts_with("Field."));
    if (k_Sealed)
    {
        return;
    }
    const bool k_AllowedSharedCarrier =
        made.m_Form == Type::Form::SharedReference && made.m_Element &&
        ((made.m_Element->m_Form == Type::Form::Named && made.m_Element->RefStruct() &&
          !TupleStructure(program, *made.m_Element)) ||
         (made.m_Element->m_Form == Type::Form::SharedReference && !ReferencesBorrowing(*made.m_Element)));
    if (ReferencesBorrowing(made) && !k_AllowedSharedCarrier)
    {
        RecordThreadStop(
            s, DiagnosticRules::MakeDiagnostic(s, DiagnosticRules::k_NestedResult, span,
                                               "only a top-level shared reference to a ref struct or ref enum "
                                               "can be returned",
                                               "declare-result",
                                               "The checker cannot track nested loans in this result. Return "
                                               "the borrowed record by value or a direct shared reference with "
                                               "only shared loans.",
                                               {},
                                               {{"contract", DiagnosticRules::Signature(f),
                                                 "this call returns a reference carrying other loans"}}));
        return;
    }
    if (k_AllowedSharedCarrier && made.m_Element->ContainsMutableBorrow())
    {
        RecordThreadStop(
            s, DiagnosticRules::MakeDiagnostic(s, DiagnosticRules::k_MutableCarrier, span,
                                               "a returned shared reference to a ref struct or ref enum cannot "
                                               "carry mutable borrows yet",
                                               "declare-result",
                                               "The checker cannot preserve exclusive access through a shared "
                                               "result. Return a shared view of just the data the caller "
                                               "needs.",
                                               {},
                                               {{"contract", DiagnosticRules::Signature(f),
                                                 "the referenced result type contains a mutable borrow"}}));
        return;
    }
}

} // namespace Agni
