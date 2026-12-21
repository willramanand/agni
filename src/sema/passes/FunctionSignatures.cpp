#include "sema/passes/FunctionSignatures.hpp"

#include <string>
#include <vector>

#include "DiagnosticRules.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/AsyncOperations.hpp"
#include "sema/body/BorrowedResults.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/passes/CSignatures.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/passes/MethodSignatures.hpp"
#include "sema/passes/ResultBorrows.hpp"
#include "sema/passes/RuntimeSignatures.hpp"
#include "sema/passes/Signatures.hpp"
#include "sema/types/Facts.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void ResolveFunctionSignatures(Program& program, Unit& unit, DeclarationRecovery& recovery,
                               LexicalBinders& lexicalBinders, bool prepareOperations)
{
    // Impl targets first: their methods' signatures need the implementing type.
    for (auto& impl : unit.m_Module.m_StatementRecords)
    {
        recovery.Check(*unit.m_Source, impl,
                       [&]() -> SemaBailKind
                       {
                           auto target = ResolveStatementTargetNonThrowing(program, unit, impl);
                           if (!target)
                           {
                               return target.error();
                           }
                           impl.m_ResolvedTarget = std::move(*target);
                           return SemaBailKind::None;
                       });
    }
    const auto k_ResolveFunction = [&](Function& f)
    {
        recovery.Check(
            *unit.m_Source, f,
            [&]() -> SemaBailKind
            {
                const DeprecatedSuppressGuard k_FnDep(FindDeprecation(f.m_Annotations).has_value());
                const void* sigOwner = nullptr;
                if (const auto k_Dot = f.m_ConformanceStatement ? f.m_Name.rfind('.') : f.m_Name.find('.');
                    k_Dot != std::string::npos && !f.m_DefaultBodyTemplate)
                {
                    const std::string k_Key = unit.m_Module.m_Name + '.' + f.m_Name.substr(0, k_Dot);
                    if (const auto k_St = program.m_Structures->find(k_Key); k_St != program.m_Structures->end())
                    {
                        sigOwner = k_St->second;
                    }
                    else if (const auto k_En = program.m_Enumerations->find(k_Key);
                             k_En != program.m_Enumerations->end())
                    {
                        sigOwner = k_En->second;
                    }
                }
                const DeprecatedOwnerGuard k_OwnerGuard(sigOwner);
                const auto k_Binding = f.m_Generics.empty() ? lexicalBinders.end() : lexicalBinders.find(&f);
                const auto* parent = k_Binding == lexicalBinders.end() ? nullptr : k_Binding->second.m_Parent;
                if (parent)
                {
                    // The parser emits parents first. A failed bound has no
                    // usable resolution. Other signature errors do not affect
                    // the binder or prevent a literal's own diagnostics.
                    if (!lexicalBinders.at(parent).m_BoundsReady)
                    {
                        return SemaBailKind::Poisoned;
                    }
                    f.m_Generics = parent->m_Generics;
                }
                const TypeParameters k_Scope(program, f);
                if (!parent)
                {
                    ResolveBounds(program, unit, f.m_Generics, BoundSite::Function);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                if (k_Binding != lexicalBinders.end())
                {
                    k_Binding->second.m_BoundsReady = true;
                }
                std::vector<Type> written;
                if (f.m_CAbi != Function::CAbi::None)
                {
                    for (const auto& parameter : f.m_Parameters)
                    {
                        written.push_back(parameter.m_Type);
                    }
                    written.push_back(f.m_Result);
                }
                for (auto& parameter : f.m_Parameters)
                {
                    if (f.m_Closure && parameter.m_Type.m_Form == Type::Form::Named && parameter.m_Type.m_Name.Empty())
                    {
                        continue;
                    }
                    parameter.m_Type = ResolveType(program, unit, parameter.m_Type, parameter.m_Span);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                    if (parameter.m_Type.m_Name == "void")
                    {
                        return FailNonThrowing(*unit.m_Source, "E0102", "parameters cannot have type void",
                                               parameter.m_Span);
                    }
                    if (ReferencesBorrowing(parameter.m_Type) &&
                        (!parameter.m_Type.Reference() || ReferencesBorrowing(*parameter.m_Type.m_Element)))
                    {
                        auto d =
                            DiagnosticRules::Error(*unit.m_Source, DiagnosticRules::k_NestedParameter, parameter.m_Span,
                                                   "a reference to a ref struct is supported only as a whole "
                                                   "parameter type",
                                                   "declare-parameter",
                                                   "The checker cannot track inner loans through this wrapper. "
                                                   "Pass a reference to the record as a separate parameter.");
                        d.m_Facts->m_Place = parameter.m_Name;
                        if (parameter.m_Span.m_Start < parameter.m_Span.m_End &&
                            parameter.m_Span.m_End <= unit.m_Source->m_Text.size())
                        {
                            d.m_Facts->m_Origin.push_back({"declaration", unit.m_Source->Locate(parameter.m_Span),
                                                           "this parameter nests a reference to a value carrying "
                                                           "borrows"});
                        }
                        return RecordStop(*unit.m_Source, std::move(d));
                    }
                }
                // H2.1d: `never` is a result marker only, not a type (spec 7).
                if (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name == "never" && !f.m_Result.m_Args)
                {
                    f.m_NeverResult = true;
                    f.m_Result = CanonicalType("void");
                }
                else if (f.m_Closure && f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty())
                {
                    // Omitted block closure result type: filled at literal use site.
                }
                else
                {
                    f.m_Result = ResolveType(program, unit, f.m_Result, f.m_Span);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                // LC5 (D1032 / D1034): sealed FreshLoan / CarriedView results carry the
                // referent's loans without needing a named-module special case.
                const auto k_Contract = program.ContractRole(f);
                const bool k_SealedCarrier =
                    k_Contract == ContractRole::FreshLoan || k_Contract == ContractRole::CarriedView ||
                    (k_Contract == ContractRole::StaticEmptySlice && f.m_Result.m_Form == Type::Form::SharedReference &&
                     f.m_Result.Slice()) ||
                    (program.BuiltinFamily(f) == BuiltinFamily::Meta && f.m_Name.starts_with("Field."));
                bool hasBorrowedInput = false;
                for (const auto& parameter : f.m_Parameters)
                {
                    if (parameter.m_Type.ContainsBorrow())
                    {
                        hasBorrowedInput = true;
                        break;
                    }
                }
                const bool k_StaticSliceResult =
                    !hasBorrowedInput && f.m_Result.Slice() && !ReferencesBorrowing(*f.m_Result.m_Element);
                if (ReferencesBorrowing(f.m_Result) && !k_SealedCarrier && !k_StaticSliceResult &&
                    !IsDeferredParamRefResult(f) &&
                    (f.m_Result.m_Form != Type::Form::SharedReference ||
                     f.m_Result.m_Element->m_Form != Type::Form::Named || !f.m_Result.m_Element->RefStruct() ||
                     TupleStructure(program, *f.m_Result.m_Element)))
                {
                    auto d = DiagnosticRules::Error(*unit.m_Source, DiagnosticRules::k_NestedResult, f.m_Span,
                                                    "only a top-level shared reference to a ref struct or ref enum can "
                                                    "be "
                                                    "returned",
                                                    "declare-result",
                                                    "The checker cannot track nested loans in this result. Return the "
                                                    "borrowed record by value or a direct shared reference with only "
                                                    "shared loans.");
                    const Span k_Sig = DiagnosticRules::Signature(f);
                    if (k_Sig.m_Start < k_Sig.m_End && k_Sig.m_End <= unit.m_Source->m_Text.size())
                    {
                        d.m_Facts->m_Origin.push_back({"contract", unit.m_Source->Locate(k_Sig),
                                                       "this result requires tracking a reference carrying other "
                                                       "loans"});
                    }
                    return RecordStop(*unit.m_Source, std::move(d));
                }
                if (const auto k_Bail = CheckClosureParameters(program, *unit.m_Source, f);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (const auto k_Bail = ValidateCallerParameters(program, *unit.m_Source, f.m_Parameters,
                                                                 f.m_CAbi != Function::CAbi::None);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (f.m_CAbi != Function::CAbi::None)
                {
                    if (const auto k_Bail = CheckCSignature(program, unit, f, written); k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                }
                if (!f.m_DestructorTarget.empty())
                {
                    return ResolveDestructor(program, unit, f);
                }
                if (const auto k_Bail = ResolveMethod(program, unit, f); k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (const auto k_Bail = ResolveRuntimeSignature(program, unit, f, k_Contract);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                return ResolveResultBorrows(program, *unit.m_Source, f, k_Contract);
            });
    };
    for (auto& f : unit.m_Module.m_Functions)
    {
        k_ResolveFunction(f);
    }
    if (const auto k_Bail = CheckScopeEntries(program, unit); k_Bail != SemaBailKind::None)
    {
        recovery.Stop(k_Bail);
        return;
    }
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        if (fp->m_DefaultBodyTemplate)
        {
            k_ResolveFunction(*fp);
            if (fp->m_AsyncFunction && prepareOperations)
            {
                EnsureAsyncOperation(program, unit, *unit.m_Source, *fp);
                if (HasThreadBail())
                {
                    recovery.Stop(CurrentThreadBail());
                    return;
                }
            }
        }
    }
}

} // namespace Agni
