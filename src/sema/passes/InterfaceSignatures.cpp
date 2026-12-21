#include "sema/passes/InterfaceSignatures.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/ReceiverKind.hpp"
#include "sema/conformance/InterfaceGraph.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/passes/Signatures.hpp"
#include "sema/passes/Units.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void ResolveInterfaceSignatures(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery,
                                RequirementMatcher& requirements)
{
    // Edition 3 (§3.2, C04-C07): resolve parent edges, enforce visibility/privacy,
    // detect cycles, and flatten vtable slots before resolving requirements and defaults.
    ResolveInterfaceParents(program, units, recovery);

    // Requirement types and default body templates resolve across every unit
    // BEFORE any unit's functions, statements, or conformances run
    // (units_in_index_order starts at unit 0).
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
        auto& unit = program.m_Units[k_Index];
        for (size_t ifaceIdx = 0; ifaceIdx < unit->m_Module.m_Interfaces.size(); ++ifaceIdx)
        {
            auto& interface = unit->m_Module.m_Interfaces[ifaceIdx];
            recovery.Check(
                *unit->m_Source, interface,
                [&]() -> SemaBailKind
                {
                    const DeprecatedSuppressGuard k_IfaceDep(FindDeprecation(interface.m_Annotations).has_value());
                    for (const auto& r : interface.m_Requirements)
                    {
                        if (r.m_Generics.empty())
                        {
                            for (const auto& parameter : r.m_Parameters)
                            {
                                if (const auto k_Bail = requirements.ResolveNonThrowing(
                                        *unit, interface, parameter.m_Type, parameter.m_Span);
                                    k_Bail != SemaBailKind::None)
                                {
                                    return k_Bail;
                                }
                            }
                            if (const auto k_Bail =
                                    ValidateCallerParameters(program, *unit->m_Source, r.m_Parameters, false);
                                k_Bail != SemaBailKind::None)
                            {
                                return k_Bail;
                            }
                            if (const auto k_Bail =
                                    requirements.ResolveNonThrowing(*unit, interface, r.m_Result, r.m_Span);
                                k_Bail != SemaBailKind::None)
                            {
                                return k_Bail;
                            }
                            if (!r.m_Body)
                            {
                                if (const auto k_Bail =
                                        CheckRequirementSources(*unit->m_Source, interface, r, requirements.Parts());
                                    k_Bail != SemaBailKind::None)
                                {
                                    return k_Bail;
                                }
                            }
                        }
                        if (!r.m_Body || r.m_Generics.empty())
                        {
                            if (const auto k_Bail = CheckLendingRequirement(*unit->m_Source, interface, r);
                                k_Bail != SemaBailKind::None)
                            {
                                return k_Bail;
                            }
                        }
                    }
                    for (const auto& a : interface.m_Types)
                    {
                        AssociatedTypeBound(program, *unit,
                                            a); // R4-2: bounds resolve, used or not
                    }
                    return SemaBailKind::None;
                });
            if (interface.m_Poisoned)
            {
                continue;
            }
            for (size_t reqIdx = 0; reqIdx < interface.m_Requirements.size(); ++reqIdx)
            {
                auto& r = interface.m_Requirements[reqIdx];
                r.m_Receiver = !r.m_AssociatedSyntax && HasSelfParameter(r.m_Parameters);
                if (!r.m_Body)
                {
                    continue;
                }
                auto tmpl = std::make_unique<Function>();
                tmpl->m_Name = "$default$" + interface.m_Name + '.' + r.m_Name;
                tmpl->m_LinkName =
                    "agni_fn_" + unit->m_Module.m_Name + "$$default$" + interface.m_Name + '.' + r.m_Name;
                tmpl->m_Span = r.m_Span;
                tmpl->m_PublicSymbol = interface.m_PublicSymbol;
                tmpl->m_UnsafeFunction = r.m_UnsafeFunction;
                tmpl->m_AsyncFunction = r.m_AsyncFunction;
                tmpl->m_Receiver = !r.m_AssociatedSyntax && HasSelfParameter(r.m_Parameters);
                tmpl->m_WrittenReceiverMode = r.m_WrittenReceiverMode;
                tmpl->m_AssociatedSyntax = r.m_AssociatedSyntax;
                tmpl->m_ExpressionBody = r.m_ExpressionBody;
                tmpl->m_DefaultBodyTemplate = true;
                tmpl->m_TargetConditions = interface.m_TargetConditions;
                tmpl->m_BorrowFrom = r.m_BorrowFrom;
                tmpl->m_BorrowFromMore = r.m_BorrowFromMore;
                tmpl->m_BorrowFromFields = r.m_BorrowFromFields;
                tmpl->m_BorrowCarried = r.m_BorrowCarried;
                GenericParam selfP;
                selfP.m_Name = "Self";
                selfP.m_Span = interface.m_Span;
                selfP.m_Ref = std::ranges::any_of(interface.m_Types,
                                                  [](const AssociatedType& a)
                                                  {
                                                      return a.m_Ref;
                                                  }) ||
                              program.IsLangItem(LangItem::Iterator, &interface);
                selfP.m_Type = ScopedParameter(*unit, r.m_Span, "Self");
                selfP.m_Interfaces.emplace_back(unit.get(), &interface);
                std::vector<Type> selfIargs;
                selfIargs.reserve(interface.m_Generics.size());
                for (const auto& g : interface.m_Generics)
                {
                    selfIargs.push_back(ScopedParameter(*unit, r.m_Span, g.m_Name));
                }
                selfP.m_InterfaceArgs.push_back(std::move(selfIargs));
                const auto k_TransitiveParents =
                    CollectTransitiveParents(interface, selfP.m_InterfaceArgs.front(), program, &selfP.m_Type);
                for (const auto& reach : k_TransitiveParents)
                {
                    if (!reach.m_Interface || reach.m_Interface->m_Poisoned)
                    {
                        continue;
                    }
                    if (!selfP.m_Ref && (std::ranges::any_of(reach.m_Interface->m_Types,
                                                             [](const AssociatedType& a)
                                                             {
                                                                 return a.m_Ref;
                                                             }) ||
                                         program.IsLangItem(LangItem::Iterator, reach.m_Interface)))
                    {
                        selfP.m_Ref = true;
                    }
                    Unit* parentUnit = FindInterfaceUnit(program, *reach.m_Interface);
                    selfP.m_Interfaces.emplace_back(parentUnit, reach.m_Interface);
                    selfP.m_InterfaceArgs.push_back(reach.m_Args);
                }
                const auto k_AppendAssocProjections = [&](Unit* ownerUnit, const Interface& iface)
                {
                    if (!ownerUnit)
                    {
                        return;
                    }
                    for (const auto& a : iface.m_Types)
                    {
                        const std::string k_ProjName = "Self." + a.m_Name;
                        if (std::ranges::any_of(selfP.m_Projections,
                                                [&](const GenericParam& existing)
                                                {
                                                    return existing.m_Name == k_ProjName;
                                                }))
                        {
                            continue;
                        }
                        const auto* bound = AssociatedTypeBound(program, *ownerUnit, a);
                        if (!bound)
                        {
                            continue;
                        }
                        GenericParam q;
                        q.m_Name = k_ProjName;
                        q.m_Span = interface.m_Span;
                        q.m_Type =
                            ProjectionType(selfP.m_Type, a.m_Name, a.m_Ref, AssociatedCopies(a), bound->m_PlainBound,
                                           bound->m_ShareBound, bound->m_TransferBound, bound->m_ReloadSafeBound);
                        q.m_Interfaces = bound->m_Interfaces;
                        q.m_InterfaceArgs = bound->m_InterfaceArgs;
                        q.m_CopyBound = bound->m_CopyBound;
                        q.m_PlainBound = bound->m_PlainBound;
                        q.m_ShareBound = bound->m_ShareBound;
                        q.m_TransferBound = bound->m_TransferBound;
                        q.m_ReloadSafeBound = bound->m_ReloadSafeBound;
                        selfP.m_Projections.push_back(std::move(q));
                    }
                };
                k_AppendAssocProjections(unit.get(), interface);
                for (const auto& reach : k_TransitiveParents)
                {
                    if (reach.m_Interface && !reach.m_Interface->m_Poisoned)
                    {
                        k_AppendAssocProjections(FindInterfaceUnit(program, *reach.m_Interface), *reach.m_Interface);
                    }
                }
                AppendAsyncOpProjections(program, selfP, selfP.m_Type, unit.get(), interface, interface.m_Span,
                                         "Self.");
                for (const auto& reach : k_TransitiveParents)
                {
                    if (reach.m_Interface && !reach.m_Interface->m_Poisoned)
                    {
                        AppendAsyncOpProjections(program, selfP, selfP.m_Type,
                                                 FindInterfaceUnit(program, *reach.m_Interface), *reach.m_Interface,
                                                 interface.m_Span, "Self.");
                    }
                }
                tmpl->m_Generics.push_back(std::move(selfP));
                for (const auto& g : interface.m_Generics)
                {
                    GenericParam gp = g;
                    gp.m_DefaultType.Reset();
                    gp.m_Type = ScopedParameter(*unit, r.m_Span, gp.m_Name);
                    tmpl->m_Generics.push_back(std::move(gp));
                }
                for (const auto& g : r.m_Generics)
                {
                    GenericParam gp = g;
                    gp.m_DefaultType.Reset();
                    gp.m_Type = ScopedParameter(*unit, r.m_Span, gp.m_Name);
                    tmpl->m_Generics.push_back(std::move(gp));
                }
                tmpl->m_Result = r.m_Result;
                tmpl->m_Parameters = r.m_Parameters;
                tmpl->m_Body = std::move(r.m_Body);
                unit->m_Module.m_SynthesizedMethods.push_back(std::move(tmpl));
                r.m_DefaultTemplate = unit->m_Module.m_SynthesizedMethods.back().get();
            }
        }
    }
}

} // namespace Agni
