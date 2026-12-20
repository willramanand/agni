#include "sema/passes/SignatureBounds.hpp"

#include <utility>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void BeginSignatureBounds(Program& program)
{
    program.m_InstanceBoundsReady = false;
    program.m_InstanceBoundChecks.clear();
    program.m_AliasBoundChecks.clear();
    program.m_DeferredCopy.clear();
    program.m_DeferredBounds.clear();
}
auto ResolvePendingSignatureBounds(Program& program) -> SemaBailKind
{
    ReprojectInstanceFields(program);
    // D478: every conformance is known now; instances written before it check
    // their bounds.
    program.m_InstanceBoundsReady = true;
    auto pending = std::move(program.m_InstanceBoundChecks);
    program.m_InstanceBoundChecks.clear();
    for (auto& [name, use, span] : pending)
    {
        const Structure* s = nullptr;
        const Enumeration* e = nullptr;
        if (const auto k_Found = program.m_Structures->find(name); k_Found != program.m_Structures->end())
        {
            s = k_Found->second;
        }
        else if (const auto k_En = program.m_Enumerations->find(name); k_En != program.m_Enumerations->end())
        {
            e = k_En->second;
        }
        const auto* generic =
            s ? static_cast<const void*>(s->m_InstanceOf) : (e ? static_cast<const void*>(e->m_InstanceOf) : nullptr);
        if (!generic)
        {
            continue; // the instance failed to make (already reported)
        }
        const auto k_Outcome = RecoverNonThrowing(
            *use->m_Source,
            [&]
            {
                CheckInstanceBounds(program, s ? s->m_InstanceOf->m_Generics : e->m_InstanceOf->m_Generics,
                                    s ? s->m_InstanceArgs : e->m_InstanceArgs,
                                    s ? s->m_InstanceOf->m_Name : e->m_InstanceOf->m_Name, *use, span);
            });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            return k_Outcome.m_Bail;
        }
    }
    auto pendingAliases = std::move(program.m_AliasBoundChecks);
    program.m_AliasBoundChecks.clear();
    for (auto& [alias, args, use, span] : pendingAliases)
    {
        const auto k_Outcome =
            RecoverNonThrowing(*use->m_Source,
                               [&]
                               {
                                   CheckInstanceBounds(program, alias->m_Generics, args, alias->m_Name, *use, span);
                               });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            return k_Outcome.m_Bail;
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
