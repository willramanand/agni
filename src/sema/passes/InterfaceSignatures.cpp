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
#include "sema/associated_types.h"
#include "sema/conformance/Requirements.hpp"
#include "sema/generics/bounds.h"
#include "sema/generics/parameters.h"
#include "sema/generics/self_types.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/passes/signatures.h"
#include "sema/passes/units.h"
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
        const ScopedUnitVisit visiting(program, program.units[index].get());
        auto& unit = program.units[index];
        for (size_t iface_idx = 0; iface_idx < unit->module.interfaces.size(); ++iface_idx)
        {
            auto& interface = unit->module.interfaces[iface_idx];
            recovery.Check(*unit->source, interface,
                           [&]() -> SemaBailKind
                           {
                               const DeprecatedSuppressGuard iface_dep(
                                   FindDeprecation(interface.annotations).has_value());
                               for (const auto& r : interface.requirements)
                               {
                                   if (r.generics.empty())
                                   {
                                       for (const auto& parameter : r.parameters)
                                       {
                                           if (const auto bail = requirements.ResolveNonThrowing(
                                                   *unit, interface, parameter.type, parameter.span);
                                               bail != SemaBailKind::None)
                                           {
                                               return bail;
                                           }
                                       }
                                       if (const auto bail =
                                               ValidateCallerParameters(program, *unit->source, r.parameters, false);
                                           bail != SemaBailKind::None)
                                       {
                                           return bail;
                                       }
                                       if (const auto bail =
                                               requirements.ResolveNonThrowing(*unit, interface, r.result, r.span);
                                           bail != SemaBailKind::None)
                                       {
                                           return bail;
                                       }
                                       if (!r.body)
                                       {
                                           if (const auto bail = CheckRequirementSources(*unit->source, interface, r,
                                                                                         requirements.Parts());
                                               bail != SemaBailKind::None)
                                           {
                                               return bail;
                                           }
                                       }
                                   }
                                   if (!r.body || r.generics.empty())
                                   {
                                       if (const auto bail = CheckLendingRequirement(*unit->source, interface, r);
                                           bail != SemaBailKind::None)
                                       {
                                           return bail;
                                       }
                                   }
                               }
                               for (const auto& a : interface.types)
                               {
                                   AssociatedTypeBound(program, *unit,
                                                       a); // R4-2: bounds resolve, used or not
                               }
                               return SemaBailKind::None;
                           });
            if (interface.poisoned)
            {
                continue;
            }
            for (size_t req_idx = 0; req_idx < interface.requirements.size(); ++req_idx)
            {
                auto& r = interface.requirements[req_idx];
                if (!r.body)
                {
                    continue;
                }
                auto tmpl = std::make_unique<Function>();
                tmpl->name = "$default$" + interface.name + '.' + r.name;
                tmpl->link_name = "crux_fn_" + unit->module.name + "$$default$" + interface.name + '.' + r.name;
                tmpl->span = r.span;
                tmpl->public_symbol = interface.public_symbol;
                tmpl->unsafe_function = r.unsafe_function;
                tmpl->async_function = r.async_function;
                tmpl->receiver = !r.parameters.empty() && r.parameters[0].name == "self";
                tmpl->default_body_template = true;
                tmpl->target_conditions = interface.target_conditions;
                tmpl->borrow_from = r.borrow_from;
                tmpl->borrow_from_more = r.borrow_from_more;
                tmpl->borrow_from_fields = r.borrow_from_fields;
                tmpl->borrow_carried = r.borrow_carried;
                GenericParam self_p;
                self_p.name = "Self";
                self_p.span = interface.span;
                self_p.ref = std::ranges::any_of(interface.types,
                                                 [](const AssociatedType& a)
                                                 {
                                                     return a.ref;
                                                 }) ||
                             program.is_lang_item(LangItem::Iterator, &interface);
                self_p.type = ScopedParameter(*unit, r.span, "Self");
                self_p.interfaces.emplace_back(unit.get(), &interface);
                std::vector<Type> self_iargs;
                self_iargs.reserve(interface.generics.size());
                for (const auto& g : interface.generics)
                {
                    self_iargs.push_back(ScopedParameter(*unit, r.span, g.name));
                }
                self_p.interface_args.push_back(std::move(self_iargs));
                for (const auto& a : interface.types)
                {
                    const auto* bound = AssociatedTypeBound(program, *unit, a);
                    if (!bound)
                    {
                        continue;
                    }
                    GenericParam q;
                    q.name = "Self." + a.name;
                    q.span = interface.span;
                    q.type = projection_type(self_p.type, a.name, a.ref, associated_copies(a), bound->plain_bound,
                                             bound->share_bound, bound->transfer_bound, bound->reload_safe_bound);
                    q.interfaces = bound->interfaces;
                    q.interface_args = bound->interface_args;
                    q.copy_bound = bound->copy_bound;
                    q.plain_bound = bound->plain_bound;
                    q.share_bound = bound->share_bound;
                    q.transfer_bound = bound->transfer_bound;
                    q.reload_safe_bound = bound->reload_safe_bound;
                    self_p.projections.push_back(std::move(q));
                }
                AppendAsyncOpProjections(program, self_p, self_p.type, unit.get(), interface, interface.span, "Self.");
                tmpl->generics.push_back(std::move(self_p));
                for (const auto& g : interface.generics)
                {
                    GenericParam gp = g;
                    gp.default_type.reset();
                    gp.type = ScopedParameter(*unit, r.span, gp.name);
                    tmpl->generics.push_back(std::move(gp));
                }
                for (const auto& g : r.generics)
                {
                    GenericParam gp = g;
                    gp.default_type.reset();
                    gp.type = ScopedParameter(*unit, r.span, gp.name);
                    tmpl->generics.push_back(std::move(gp));
                }
                tmpl->result = r.result;
                tmpl->parameters = r.parameters;
                tmpl->body = std::move(r.body);
                unit->module.synthesized_methods.push_back(std::move(tmpl));
                r.default_template = unit->module.synthesized_methods.back().get();
            }
        }
    }
}

} // namespace Agni
