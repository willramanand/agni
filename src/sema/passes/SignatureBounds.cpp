#include "sema/passes/SignatureBounds.hpp"

#include <utility>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/associated_types.h"
#include "sema/generics/instance_bounds.h"
#include "sema/passes/declaration_recovery.h"
#include "source/SourceFile.hpp"

namespace Agni
{

void BeginSignatureBounds(Program& program)
{
    program.instance_bounds_ready = false;
    program.instance_bound_checks.clear();
    program.alias_bound_checks.clear();
    program.deferred_copy.clear();
    program.deferred_bounds.clear();
}
auto ResolvePendingSignatureBounds(Program& program) -> SemaBailKind
{
    ReprojectInstanceFields(program);
    // D478: every conformance is known now; instances written before it check
    // their bounds.
    program.instance_bounds_ready = true;
    auto pending = std::move(program.instance_bound_checks);
    program.instance_bound_checks.clear();
    for (auto& [name, use, span] : pending)
    {
        const Structure* s = nullptr;
        const Enumeration* e = nullptr;
        if (auto found = program.structures->find(name); found != program.structures->end())
        {
            s = found->second;
        }
        else if (auto en = program.enumerations->find(name); en != program.enumerations->end())
        {
            e = en->second;
        }
        const auto* generic =
            s ? static_cast<const void*>(s->instance_of) : (e ? static_cast<const void*>(e->instance_of) : nullptr);
        if (!generic)
        {
            continue; // the instance failed to make (already reported)
        }
        const auto outcome = RecoverNonThrowing(
            *use->source,
            [&]
            {
                CheckInstanceBounds(program, s ? s->instance_of->generics : e->instance_of->generics,
                                    s ? s->instance_args : e->instance_args,
                                    s ? s->instance_of->name : e->instance_of->name, *use, span);
            });
        if (outcome.bail != SemaBailKind::None)
        {
            return outcome.bail;
        }
    }
    auto pending_aliases = std::move(program.alias_bound_checks);
    program.alias_bound_checks.clear();
    for (auto& [alias, args, use, span] : pending_aliases)
    {
        const auto outcome = RecoverNonThrowing(*use->source,
                                                [&]
                                                {
                                                    CheckInstanceBounds(program, alias->generics, args, alias->name,
                                                                        *use, span);
                                                });
        if (outcome.bail != SemaBailKind::None)
        {
            return outcome.bail;
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
