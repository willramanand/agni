#include "sema/passes/FunctionSignatures.hpp"

#include <string>
#include <vector>

#include "diagnostic_rules.hpp"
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
#include "sema/body/borrowed_results.h"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/bounds.h"
#include "sema/generics/type_parameters.h"
#include "sema/passes/c_signatures.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/passes/MethodSignatures.hpp"
#include "sema/passes/ResultBorrows.hpp"
#include "sema/passes/RuntimeSignatures.hpp"
#include "sema/passes/signatures.h"
#include "sema/types/facts.h"
#include "sema/types/resolve.h"
#include "source/SourceFile.hpp"

namespace Agni
{

void ResolveFunctionSignatures(Program& program, Unit& unit, DeclarationRecovery& recovery,
                               LexicalBinders& lexicalBinders, bool prepareOperations)
{
    // Impl targets first: their methods' signatures need the implementing type.
    for (auto& impl : unit.module.statement_records)
    {
        recovery.Check(*unit.source, impl,
                       [&]() -> SemaBailKind
                       {
                           auto target = ResolveStatementTargetNonThrowing(program, unit, impl);
                           if (!target)
                           {
                               return target.error();
                           }
                           impl.resolved_target = std::move(*target);
                           return SemaBailKind::None;
                       });
    }
    auto resolveFunction = [&](Function& f)
    {
        recovery.Check(
            *unit.source, f,
            [&]() -> SemaBailKind
            {
                const DeprecatedSuppressGuard fn_dep(FindDeprecation(f.annotations).has_value());
                const void* sig_owner = nullptr;
                if (const auto dot = f.conformance_statement ? f.name.rfind('.') : f.name.find('.');
                    dot != std::string::npos && !f.default_body_template)
                {
                    const std::string key = unit.module.name + '.' + f.name.substr(0, dot);
                    if (auto st = program.structures->find(key); st != program.structures->end())
                    {
                        sig_owner = st->second;
                    }
                    else if (auto en = program.enumerations->find(key); en != program.enumerations->end())
                    {
                        sig_owner = en->second;
                    }
                }
                const DeprecatedOwnerGuard owner_guard(sig_owner);
                const auto binding = f.generics.empty() ? lexicalBinders.end() : lexicalBinders.find(&f);
                const auto* parent = binding == lexicalBinders.end() ? nullptr : binding->second.parent;
                if (parent)
                {
                    // The parser emits parents first. A failed bound has no
                    // usable resolution. Other signature errors do not affect
                    // the binder or prevent a literal's own diagnostics.
                    if (!lexicalBinders.at(parent).bounds_ready)
                    {
                        return SemaBailKind::Poisoned;
                    }
                    f.generics = parent->generics;
                }
                const TypeParameters scope(program, f);
                if (!parent)
                {
                    ResolveBounds(program, unit, f.generics, BoundSite::kFunction);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                if (binding != lexicalBinders.end())
                {
                    binding->second.bounds_ready = true;
                }
                std::vector<Type> written;
                if (f.c_abi != Function::CAbi::None)
                {
                    for (const auto& parameter : f.parameters)
                    {
                        written.push_back(parameter.type);
                    }
                    written.push_back(f.result);
                }
                for (auto& parameter : f.parameters)
                {
                    if (f.closure && parameter.type.form == Type::Named && parameter.type.name.empty())
                    {
                        continue;
                    }
                    parameter.type = ResolveType(program, unit, parameter.type, parameter.span);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                    if (parameter.type.name == "void")
                    {
                        return FailNonThrowing(*unit.source, "E0102", "parameters cannot have type void",
                                               parameter.span);
                    }
                    if (ReferencesBorrowing(parameter.type) &&
                        !(parameter.type.reference() && !ReferencesBorrowing(*parameter.type.element)))
                    {
                        auto d = diagnostic_rules::error(
                            *unit.source, diagnostic_rules::nested_parameter, parameter.span,
                            "a reference to a ref struct is supported only as a whole "
                            "parameter type",
                            "declare-parameter",
                            "The checker cannot track inner loans through this wrapper. "
                            "Pass a reference to the record as a separate parameter.");
                        d.m_Facts->m_Place = parameter.name;
                        if (parameter.span.m_Start < parameter.span.m_End &&
                            parameter.span.m_End <= unit.source->m_Text.size())
                        {
                            d.m_Facts->m_Origin.push_back({"declaration", unit.source->Locate(parameter.span),
                                                       "this parameter nests a reference to a value carrying "
                                                       "borrows"});
                        }
                        return RecordStop(*unit.source, std::move(d));
                    }
                }
                // H2.1d: `never` is a result marker only, not a type (spec 7).
                if (f.result.form == Type::Named && f.result.name == "never" && !f.result.args)
                {
                    f.never_result = true;
                    f.result = canonical_type("void");
                }
                else if (f.closure && f.result.form == Type::Named && f.result.name.empty())
                {
                    // Omitted block closure result type: filled at literal use site.
                }
                else
                {
                    f.result = ResolveType(program, unit, f.result, f.span);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                // LC5 (D1032 / D1034): sealed FreshLoan / CarriedView results carry the
                // referent's loans without needing a named-module special case.
                const auto contract = program.contract_role(f);
                const bool sealed_carrier =
                    contract == ContractRole::FreshLoan || contract == ContractRole::CarriedView ||
                    (contract == ContractRole::StaticEmptySlice && f.result.form == Type::SharedReference &&
                     f.result.slice()) ||
                    (program.builtin_family(f) == BuiltinFamily::Meta && f.name.starts_with("Field."));
                bool has_borrowed_input = false;
                for (const auto& parameter : f.parameters)
                {
                    if (parameter.type.contains_borrow())
                    {
                        has_borrowed_input = true;
                        break;
                    }
                }
                const bool static_slice_result =
                    !has_borrowed_input && f.result.slice() && !ReferencesBorrowing(*f.result.element);
                if (ReferencesBorrowing(f.result) && !sealed_carrier && !static_slice_result &&
                    !IsDeferredParamRefResult(f) &&
                    !(f.result.form == Type::SharedReference && f.result.element->form == Type::Named &&
                      f.result.element->ref_struct() && !TupleStructure(program, *f.result.element)))
                {
                    auto d = diagnostic_rules::error(
                        *unit.source, diagnostic_rules::nested_result, f.span,
                        "only a top-level shared reference to a ref struct or ref enum can "
                        "be "
                        "returned",
                        "declare-result",
                        "The checker cannot track nested loans in this result. Return the "
                        "borrowed record by value or a direct shared reference with only "
                        "shared loans.");
                    const Span sig = diagnostic_rules::signature(f);
                    if (sig.m_Start < sig.m_End && sig.m_End <= unit.source->m_Text.size())
                    {
                        d.m_Facts->m_Origin.push_back({"contract", unit.source->Locate(sig),
                                                   "this result requires tracking a reference carrying other "
                                                   "loans"});
                    }
                    return RecordStop(*unit.source, std::move(d));
                }
                if (const auto bail = CheckClosureParameters(program, *unit.source, f); bail != SemaBailKind::None)
                {
                    return bail;
                }
                if (const auto bail =
                        ValidateCallerParameters(program, *unit.source, f.parameters, f.c_abi != Function::CAbi::None);
                    bail != SemaBailKind::None)
                {
                    return bail;
                }
                if (f.c_abi != Function::CAbi::None)
                {
                    if (const auto bail = CheckCSignature(program, unit, f, written); bail != SemaBailKind::None)
                    {
                        return bail;
                    }
                }
                if (!f.destructor_target.empty())
                {
                    return ResolveDestructor(program, unit, f);
                }
                if (const auto bail = ResolveMethod(program, unit, f); bail != SemaBailKind::None)
                {
                    return bail;
                }
                if (const auto bail = ResolveRuntimeSignature(program, unit, f, contract);
                    bail != SemaBailKind::None)
                {
                    return bail;
                }
                return ResolveResultBorrows(program, *unit.source, f, contract);
            });
    };
    for (auto& f : unit.module.functions)
    {
        resolveFunction(f);
    }
    if (const auto bail = CheckScopeEntries(program, unit); bail != SemaBailKind::None)
    {
        recovery.Stop(bail);
        return;
    }
    for (auto& fp : unit.module.synthesized_methods)
    {
        if (fp->default_body_template)
        {
            resolveFunction(*fp);
            if (fp->async_function && prepareOperations)
            {
                EnsureAsyncOperation(program, unit, *unit.source, *fp);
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
