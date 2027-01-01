#include "sema/conformance/Rules.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "language/LangItems.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto MissingRequirementDiagnostic(const Source& source, const Interface& interface, const std::string& owner,
                                  MissingRequirement::Kind kind, const std::string& name, const std::string& message,
                                  Span span) -> Diagnostic
{
    return DiagnosticRules::WithSubject(
        source, "E0412", message, span,
        MissingRequirement{kind, interface.m_ModuleName, interface.m_Name, owner, name});
}
// DF.3b (D124): a plain `type X;` is owned in every conformance (generic bodies
// store `T.X` freely); only `ref type X;` admits a borrowed type (reference,
// view, ref struct).
// FR-886: no associated type admits a linear type (projections never carry
// linearity, so generic bodies would drop/leak it and fail the borrow check at
// monomorphization). Parametric types and transitive concrete linear types wait
// for final traits and lang-item info in `AssociatedChecks::CheckMarkers`.
auto CheckAssociatedOwnership(Source& source, const Interface& interface, const std::string& name, const Type& resolved,
                              Span span) -> SemaBailKind
{
    for (const auto& a : interface.m_Types)
    {
        if (a.m_Name != name)
        {
            continue;
        }
        if (!TypeMentionsParameter(resolved) && resolved.ContainsLinear())
        {
            std::string message = "associated type '";
            message += name;
            message += "' of ";
            message += interface.m_Name;
            message += " cannot be linear type '";
            message += DisplayType(resolved);
            message += "'; use a '<linear V>' type parameter on the interface instead";
            return FailNonThrowing(source, "E0126", std::move(message), span);
        }
        if (!a.m_Ref && (StoresBorrow(resolved) || resolved.ContainsRefStruct()))
        {
            std::string message = "associated type '";
            message += name;
            message += "' is owned (`type ";
            message += name;
            message += ";`), so it cannot be borrowed; declare `ref type ";
            message += name;
            message += ";` in the interface";
            auto d = DiagnosticRules::Error(source, DiagnosticRules::k_BorrowAssociatedType, span, std::move(message),
                                            "define-associated-type",
                                            "Use an owned type or declare a `ref type` in the interface.");
            if (d.m_Facts)
            {
                d.m_Facts->m_Place = name;
            }
            return RecordStop(source, std::move(d));
        }
    }
    return SemaBailKind::None;
}
// R5c.1 slice 3 (D-C294): resolve a conditional conformance's head bounds and
// record them per template parameter; interface bounds only (a marker / closure
// condition is E0901).
auto RegisterConditions(Program& program, Unit& unit, std::vector<GenericParam>& statementGenerics,
                        const Interface* interface, const std::string& key, const std::string& arguments)
    -> SemaBailKind
{
    const std::pair<const Interface*, std::string> k_Slot{interface, key};
    if (statementGenerics.empty())
    {
        return SemaBailKind::None;
    }
    ResolveBounds(program, unit, statementGenerics, BoundSite::Type);
    // Conditional conformances only enforce interface bounds (`SatisfiesInterface`),
    // never `<linear T>`. Stamp `m_Linear` on statement parameters whose target
    // template (or builtin linear-admitting container) accepts linear arguments so
    // associated type checks reject them with E0126.
    const bool k_BuiltinLinearContainer = key == "Option" || key == "Result" || key == "Slice";
    const std::vector<GenericParam>* declaredGenerics = nullptr;
    if (!k_BuiltinLinearContainer)
    {
        if (program.m_Structures)
        {
            if (const auto k_S = program.m_Structures->find(key); k_S != program.m_Structures->end())
            {
                declaredGenerics = &k_S->second->m_Generics;
            }
        }
        if (!declaredGenerics && program.m_Enumerations)
        {
            if (const auto k_E = program.m_Enumerations->find(key); k_E != program.m_Enumerations->end())
            {
                declaredGenerics = &k_E->second->m_Generics;
            }
        }
    }
    Program::ConformanceConditions conditions;
    conditions.reserve(statementGenerics.size());
    for (size_t i = 0; i < statementGenerics.size(); ++i)
    {
        auto& p = statementGenerics[i];
        const GenericParam* declared =
            declaredGenerics && i < declaredGenerics->size() ? &(*declaredGenerics)[i] : nullptr;
        const bool k_AddedOwned = p.m_OwnedBound && !(declared && declared->m_OwnedBound);
        const bool k_AddedNoDrop = p.m_NoDropBound && !(declared && declared->m_NoDropBound);
        if (p.m_CopyBound || p.m_PlainBound || p.m_ShareBound || p.m_TransferBound || p.m_ReloadSafeBound ||
            p.m_RecordBound || p.m_EnumBound || k_AddedNoDrop || k_AddedOwned || p.m_FnSignature ||
            (p.m_LinearBound && !p.m_Linear))
        {
            return FailNonThrowing(*unit.m_Source, "E0901",
                                   "a conditional conformance bound is an interface; marker and "
                                   "closure bounds are not implemented here",
                                   p.m_Span);
        }
        const bool k_AdmitsLinear =
            p.m_Linear || k_BuiltinLinearContainer ||
            (declaredGenerics && i < declaredGenerics->size() && (*declaredGenerics)[i].m_Linear);
        if (k_AdmitsLinear && !p.m_ConstType && p.m_Type.m_Form == Type::Form::Parameter)
        {
            if (!p.m_Type.m_Traits)
            {
                p.m_Type.m_Traits = std::make_shared<TypeTraits>();
            }
            p.m_Type.m_Traits->m_Copyable = false;
            p.m_Type.m_Traits->m_Linear = true;
            p.m_Type.m_Traits->m_LinearRoot = true;
            p.m_Type.m_Traits->m_Share = false;
            p.m_Type.m_Traits->m_Transfer = false;
            p.m_Type.m_Traits->m_ReloadSafe = false;
            p.m_Type.m_Traits->m_Plain = false;
            p.m_Type.m_Traits->m_ZeroValid = false;
        }
        std::vector<Program::ConformanceBound> bounds;
        bounds.reserve(p.m_Interfaces.size());
        for (size_t j = 0; j < p.m_Interfaces.size(); ++j)
        {
            bounds.push_back({p.m_Interfaces[j].second, p.m_InterfaceArgs[j]});
        }
        conditions.push_back(std::move(bounds));
    }
    program.m_ConformanceConditions[k_Slot][arguments] = std::move(conditions);
    return SemaBailKind::None;
}
// R5c.1 slice 2 review: a bounded member `fn Owner<T: B>.m` answers only
// instances meeting its bounds, but a conformance's method serves every
// instance of the owner and a bound dispatch skips the added bounds. Slice 3
// (D-C294): it may serve a conditional conformance whose head names each of its
// bounds (`Box<T: ops::Eq> impl ops::Eq;`), as then only instances meeting them
// conform; otherwise E0419 with that spelling.
auto CheckRequirementBounds(Source& source, const std::string& path, const Function& f,
                            const std::vector<GenericParam>& statementGenerics) -> SemaBailKind
{
    for (size_t i = 0; i < f.m_OwnerBounds.size() && i < f.m_Generics.size(); ++i)
    {
        if (f.m_OwnerBounds[i].m_Bounds.empty())
        {
            continue;
        }
        const auto* condition = i < statementGenerics.size() ? &statementGenerics[i] : nullptr;
        // merge_owner_bounds appends the member's bounds after the template's own;
        // a builtin marker / closure bound is never a condition
        // (register_conditions).
        size_t added = 0;
        bool covered = true;
        const auto& param = f.m_Generics[i];
        const auto k_IsNonConditionBound = [&](const std::string& b) -> bool
        {
            return b == "Copy" || b == "Linear" || b == "Plain" || b == "Share" || b == "Transfer" ||
                   b == "ReloadSafe" || b == "NoDrop" || b == "Owned" || b == "Fn" || b == "FnMut" || b == "FnOnce" ||
                   (param.m_RecordBound && (b == "Record" || b.ends_with(".Record"))) ||
                   (param.m_EnumBound && (b == "Enum" || b.ends_with(".Enum")));
        };
        for (const auto& b : f.m_OwnerBounds[i].m_Bounds)
        {
            if (k_IsNonConditionBound(b))
            {
                covered = false;
            }
            else
            {
                ++added;
            }
        }
        const auto k_Count = param.m_Interfaces.size();
        if (added > k_Count)
        {
            covered = false;
            added = k_Count;
        }
        // Order supplies only the default Eq. Match the arguments of every member
        // requirement against those of the same resolved interface in the head.
        for (size_t j = k_Count - added; covered && j < k_Count; ++j)
        {
            covered = false;
            for (size_t k = 0; condition && k < condition->m_Interfaces.size(); ++k)
            {
                if (param.m_Interfaces[j].second == condition->m_Interfaces[k].second &&
                    param.m_InterfaceArgs[j] == condition->m_InterfaceArgs[k])
                {
                    covered = true;
                    break;
                }
            }
        }
        if (covered)
        {
            continue;
        }
        const auto k_Dot = f.m_Name.rfind('.');
        std::string message = "a bounded member cannot implement ";
        message += path;
        message += '.';
        message += f.m_Name.substr(k_Dot + 1);
        message += " for every instance; make the conformance conditional: `";
        message += f.m_Name.substr(0, k_Dot);
        message += '<';
        for (size_t k = 0; k < f.m_OwnerBounds.size(); ++k)
        {
            message += k ? ", " : "";
            message += f.m_OwnerBounds[k].m_Name;
            for (size_t b = 0; b < f.m_OwnerBounds[k].m_Bounds.size(); ++b)
            {
                message += b ? " + " : ": ";
                message += f.m_OwnerBounds[k].m_Bounds[b];
            }
        }
        message += "> impl ";
        message += path;
        message += ";`";
        return FailNonThrowing(source, "E0419", std::move(message), f.m_Span);
    }
    return SemaBailKind::None;
}
// c7 slice 5 (spec 11 Operators, D737): an operator method cannot declare
// `fails` (it may trap like built-in arithmetic); E0413 with that reason
// instead of the bare signature mismatch. `async` fns are not parsed yet (E0901
// at the declaration).
auto CheckOperatorResult(const Program& program, Source& source, const Interface& interface, const Function& f)
    -> SemaBailKind
{
    if (f.m_Result.m_Form == Type::Form::Result && program.OperatorRole(&interface) != LangItem::Count)
    {
        return FailNonThrowing(source, "E0413",
                               "operator method '" + f.m_Name.substr(f.m_Name.rfind('.') + 1) +
                                   "' cannot declare `fails` (spec 11 Operators: operator methods "
                                   "may trap like built-in arithmetic, not fail)",
                               f.m_Span);
    }
    return SemaBailKind::None;
}

} // namespace Agni
