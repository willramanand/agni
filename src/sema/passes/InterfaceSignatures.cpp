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
    // Requirement types and default body templates resolve across every unit
    // BEFORE any unit's functions, statements, or conformances run
    // (units_in_index_order starts at unit 0).
    for (size_t index : units.DeclarationOrder())
    {
        const ScopedUnitVisit visiting(program, program.m_Units[index].get());
        auto& unit = program.m_Units[index];
        for (size_t iface_idx = 0; iface_idx < unit->m_Module.m_Interfaces.size(); ++iface_idx)
        {
            auto& interface = unit->m_Module.m_Interfaces[iface_idx];
            recovery.Check(*unit->m_Source, interface,
                           [&]() -> SemaBailKind
                           {
                               const DeprecatedSuppressGuard iface_dep(
                                   FindDeprecation(interface.m_Annotations).has_value());
                               for (const auto& r : interface.m_Requirements)
                               {
                                   if (r.m_Generics.empty())
                                   {
                                       for (const auto& parameter : r.m_Parameters)
                                       {
                                           if (const auto bail = requirements.ResolveNonThrowing(
                                                   *unit, interface, parameter.m_Type, parameter.m_Span);
                                               bail != SemaBailKind::None)
                                           {
                                               return bail;
                                           }
                                       }
                                       if (const auto bail =
                                               ValidateCallerParameters(program, *unit->m_Source, r.m_Parameters, false);
                                           bail != SemaBailKind::None)
                                       {
                                           return bail;
                                       }
                                       if (const auto bail =
                                               requirements.ResolveNonThrowing(*unit, interface, r.m_Result, r.m_Span);
                                           bail != SemaBailKind::None)
                                       {
                                           return bail;
                                       }
                                       if (!r.m_Body)
                                       {
                                           if (const auto bail = CheckRequirementSources(*unit->m_Source, interface, r,
                                                                                         requirements.Parts());
                                               bail != SemaBailKind::None)
                                           {
                                               return bail;
                                           }
                                       }
                                   }
                                   if (!r.m_Body || r.m_Generics.empty())
                                   {
                                       if (const auto bail = CheckLendingRequirement(*unit->m_Source, interface, r);
                                           bail != SemaBailKind::None)
                                       {
                                           return bail;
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
            for (size_t req_idx = 0; req_idx < interface.m_Requirements.size(); ++req_idx)
            {
                auto& r = interface.m_Requirements[req_idx];
                if (!r.m_Body)
                {
                    continue;
                }
                auto tmpl = std::make_unique<Function>();
                tmpl->m_Name = "$default$" + interface.m_Name + '.' + r.m_Name;
                tmpl->m_LinkName = "crux_fn_" + unit->m_Module.m_Name + "$$default$" + interface.m_Name + '.' + r.m_Name;
                tmpl->m_Span = r.m_Span;
                tmpl->m_PublicSymbol = interface.m_PublicSymbol;
                tmpl->m_UnsafeFunction = r.m_UnsafeFunction;
                tmpl->m_AsyncFunction = r.m_AsyncFunction;
                tmpl->m_Receiver = !r.m_Parameters.empty() && r.m_Parameters[0].m_Name == "self";
                tmpl->m_DefaultBodyTemplate = true;
                tmpl->m_TargetConditions = interface.m_TargetConditions;
                tmpl->m_BorrowFrom = r.m_BorrowFrom;
                tmpl->m_BorrowFromMore = r.m_BorrowFromMore;
                tmpl->m_BorrowFromFields = r.m_BorrowFromFields;
                tmpl->m_BorrowCarried = r.m_BorrowCarried;
                GenericParam self_p;
                self_p.m_Name = "Self";
                self_p.m_Span = interface.m_Span;
                self_p.m_Ref = std::ranges::any_of(interface.m_Types,
                                                 [](const AssociatedType& a)
                                                 {
                                                     return a.m_Ref;
                                                 }) ||
                             program.IsLangItem(LangItem::Iterator, &interface);
                self_p.m_Type = ScopedParameter(*unit, r.m_Span, "Self");
                self_p.m_Interfaces.emplace_back(unit.get(), &interface);
                std::vector<Type> self_iargs;
                self_iargs.reserve(interface.m_Generics.size());
                for (const auto& g : interface.m_Generics)
                {
                    self_iargs.push_back(ScopedParameter(*unit, r.m_Span, g.m_Name));
                }
                self_p.m_InterfaceArgs.push_back(std::move(self_iargs));
                for (const auto& a : interface.m_Types)
                {
                    const auto* bound = AssociatedTypeBound(program, *unit, a);
                    if (!bound)
                    {
                        continue;
                    }
                    GenericParam q;
                    q.m_Name = "Self." + a.m_Name;
                    q.m_Span = interface.m_Span;
                    q.m_Type = projection_type(self_p.m_Type, a.m_Name, a.m_Ref, associated_copies(a), bound->m_PlainBound,
                                             bound->m_ShareBound, bound->m_TransferBound, bound->m_ReloadSafeBound);
                    q.m_Interfaces = bound->m_Interfaces;
                    q.m_InterfaceArgs = bound->m_InterfaceArgs;
                    q.m_CopyBound = bound->m_CopyBound;
                    q.m_PlainBound = bound->m_PlainBound;
                    q.m_ShareBound = bound->m_ShareBound;
                    q.m_TransferBound = bound->m_TransferBound;
                    q.m_ReloadSafeBound = bound->m_ReloadSafeBound;
                    self_p.m_Projections.push_back(std::move(q));
                }
                AppendAsyncOpProjections(program, self_p, self_p.m_Type, unit.get(), interface, interface.m_Span, "Self.");
                tmpl->m_Generics.push_back(std::move(self_p));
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
