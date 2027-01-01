#include "sema/generics/InstanceBounds.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/CallableBounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/MarkerBounds.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto InstanceBoundMessage(const Program& program, const Type& argument, const std::string& bound,
                          const std::string& parameter, const std::string& owner) -> std::string
{
    return "type " + DisplayDiagnosticType(program, argument) + " does not implement " + bound +
           ", required by the bound of '" + parameter + "' in " + DisplayDiagnosticType(program, Type{owner});
}

void CheckInstanceBoundParam(Program& program, const std::vector<GenericParam>& generics, size_t i,
                             const std::vector<Type>& args, const std::string& name, Unit& use, Span span,
                             bool allowDefer, bool& deferredOut)
{
    const auto& p = generics[i];
    const auto& argument = args[i];
    const GenericParam* declared = nullptr;
    if (argument.m_Form == Type::Form::Parameter)
    {
        declared = ScopeTypeParameter(program, argument);
        if (!declared)
        {
            return; // a projection `T.Name` or a parameter outside any scope: not
                    // checked
        }
    }
    else if (TypeMentionsParameter(argument))
    {
        return; // a parametric composite (`S<Opt<T>>`): checked per concrete
                // instance
    }
    const auto k_Unmet = [&](const std::string& boundName, const char* code, const std::string& hint = {})
    {
        Source* errSrcPtr = ActiveUnitSource(use);
        if (!errSrcPtr)
        {
            return;
        }
        auto& errSrc = *errSrcPtr;
        auto message = InstanceBoundMessage(program, argument, boundName, p.m_Name, name);
        if (std::string_view(code) == "E0863" || std::string_view(code) == "E0864")
        {
            RejectMarkerBound(program, errSrc, span, argument, p, BoundOwner(program, generics), boundName,
                              "instantiate-type", message, hint);
            return;
        }
        message += BoundFailureTail(program, boundName, argument);
        message += hint;
        RecordThreadStop(errSrc, code, std::move(message), span);
    };
    const bool k_DeferCopy = allowDefer && p.m_CopyBound && !declared && ReadsNominalCopy(argument);
    const bool k_DeferNoDrop = allowDefer && p.m_NoDropBound && !declared && ReadsNominalCopy(argument);
    const bool k_DeferPlain = allowDefer && p.m_PlainBound && !declared && ReadsNominalPlain(argument);
    const bool k_DeferShare = allowDefer && p.m_ShareBound && !declared && ReadsNominalMarker(argument);
    const bool k_DeferTransfer = allowDefer && p.m_TransferBound && !declared && ReadsNominalMarker(argument);
    const bool k_DeferReload = allowDefer && p.m_ReloadSafeBound && !declared && ReadsNominalReloadSafe(argument);
    if (k_DeferCopy || k_DeferNoDrop || k_DeferPlain || k_DeferShare || k_DeferTransfer || k_DeferReload)
    {
        deferredOut = true;
        return;
    }
    if (p.m_CopyBound && !(declared ? declared->m_CopyBound || declared->m_PlainBound : argument.Copyable()))
    {
        k_Unmet("Copy", "E0102");
        return;
    }
    if (p.m_FnSignature)
    {
        const Type k_Expected = SubstituteTypeParams(program, generics, args, *p.m_FnSignature);
        if (HasThreadBail())
        {
            return;
        }
        const bool k_Satisfies = SatisfiesFnBound(program, p, k_Expected, argument, declared);
        if (HasThreadBail())
        {
            return;
        }
        if (!k_Satisfies)
        {
            k_Unmet(std::string(p.m_FnBoundOnce      ? "FnOnce"
                                : p.m_FnBoundMutable ? "FnMut"
                                                     : "Fn") +
                        DisplayDiagnosticType(program, k_Expected).substr(2),
                    "E0414");
            return;
        }
    }
    if (p.m_PlainBound && !(declared ? declared->m_PlainBound : PlainType(program, argument)))
    {
        k_Unmet("Plain", "E0832");
        return;
    }
    if (p.m_ShareBound && !MarkerType(program, argument, true))
    {
        k_Unmet("Share", "E0863");
        return;
    }
    if (p.m_TransferBound && !MarkerType(program, argument, false))
    {
        k_Unmet("Transfer", "E0863");
        return;
    }
    if (p.m_ReloadSafeBound && !MarkerType(program, argument, MarkerKind::ReloadSafe))
    {
        k_Unmet("ReloadSafe", "E0864");
        return;
    }
    if (p.m_RecordBound && !IsMetaRecord(program, argument))
    {
        k_Unmet("meta::Record", "E0102");
        return;
    }
    if (p.m_EnumBound && !IsMetaEnum(program, argument))
    {
        k_Unmet("meta::Enum", "E0102");
        return;
    }
    if (p.m_NoDropBound && !SatisfiesNoDrop(argument, declared))
    {
        k_Unmet("NoDrop", "E0102");
        return;
    }
    if (p.m_OwnedBound && !SatisfiesOwned(argument, declared))
    {
        k_Unmet("Owned", "E0102");
        return;
    }
    if (!p.m_Interfaces.empty() && !declared && !program.m_InstanceBoundsReady)
    {
        // Concrete arg in a mixed parametric instance (`Server<T, Numbers>`) before
        // conformances register: checked via m_InstanceBoundChecks once ready.
        return;
    }
    for (size_t j = 0; j < p.m_Interfaces.size(); ++j)
    {
        const auto* interface = p.m_Interfaces[j].second;
        const auto& written = j < p.m_InterfaceArgs.size() ? p.m_InterfaceArgs[j] : std::vector<Type>{};
        std::vector<Type> resolvedArgs;
        const std::vector<Type>* boundArgs = &written;
        if (!written.empty())
        {
            resolvedArgs.reserve(written.size());
            bool substituted = false;
            for (const auto& arg : written)
            {
                if (NeedsSubstitution(arg))
                {
                    Type sub = SubstituteTypeParams(program, generics, args, arg);
                    if (HasThreadBail())
                    {
                        return;
                    }
                    resolvedArgs.push_back(std::move(sub));
                    substituted = true;
                }
                else
                {
                    resolvedArgs.push_back(arg);
                }
            }
            if (substituted)
            {
                boundArgs = &resolvedArgs;
            }
        }
        const bool k_Satisfies = SatisfiesBound(program, argument, interface, *boundArgs);
        if (HasThreadBail())
        {
            return;
        }
        if (!k_Satisfies)
        {
            k_Unmet(BoundDisplay(program, interface, *boundArgs), "E0414",
                    MissingBoundHint(program, argument, interface));
            return;
        }
        Source* useSrc = ActiveUnitSource(use);
        if (!useSrc)
        {
            return;
        }
        if (boundArgs == &resolvedArgs)
        {
            GenericParam substitutedParam = p;
            if (j < substitutedParam.m_InterfaceArgs.size())
            {
                substitutedParam.m_InterfaceArgs[j] = resolvedArgs;
            }
            CheckOutputIsSelf(program, substitutedParam, j, argument, DisplayDiagnosticType(program, Type{name}),
                              *useSrc, span);
        }
        else
        {
            CheckOutputIsSelf(program, p, j, argument, DisplayDiagnosticType(program, Type{name}), *useSrc, span);
        }
        if (HasThreadBail())
        {
            return;
        }
    }
}

} // namespace

void RecheckBounds(Program& program, const DeferredBoundCheck& check)
{
    if (!check.m_Generics)
    {
        return;
    }
    for (const size_t k_I : check.m_ParamIndices)
    {
        bool dummy = false;
        CheckInstanceBoundParam(program, *check.m_Generics, k_I, check.m_Args, check.m_Owner, *check.m_Unit,
                                check.m_Span, false, dummy);
        if (HasThreadBail())
        {
            return;
        }
    }
}

// R4c c5 slice 3 (D478): an instance's args meet its template's bounds. A
// parameter arg
// (`S<T>` in generic code) needs the same bound on its own declaration; a
// concrete one needs Copy / a conformance (checked once every impl is known:
// Program::instance_bound_checks).
void CheckInstanceBounds(Program& program, const std::vector<GenericParam>& generics, const std::vector<Type>& args,
                         const std::string& name, Unit& use, Span span)
{
    const bool k_AllowDefer = !program.m_TraitsFinal || ActiveInstanceNesting(program) > 0;
    std::vector<size_t> deferredIndices;
    for (size_t i = 0; i < generics.size() && i < args.size(); ++i)
    {
        bool deferred = false;
        CheckInstanceBoundParam(program, generics, i, args, name, use, span, k_AllowDefer, deferred);
        if (HasThreadBail())
        {
            return;
        }
        if (deferred)
        {
            deferredIndices.push_back(i);
        }
    }
    if (!deferredIndices.empty())
    {
        ActiveDeferredBounds(program).push_back({&use, span, name, &generics, args, std::move(deferredIndices)});
    }
}

} // namespace Agni
