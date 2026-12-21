#include "sema/generics/SettleInstances.hpp"

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "CapabilityGraph.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeStorage.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/NominalLayout.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto StructureHasNoPadding(const Program& program, const Structure& s) -> bool
{
    if (s.m_Type.m_Traits && (s.m_Type.m_Traits->m_Parametric || s.m_Type.m_Traits->m_NeverDrops))
    {
        return false;
    }
    if (s.HasDestructor() || s.m_CUnion || s.m_COpaque || s.m_Closure || s.m_AsyncFn ||
        (s.m_InstanceOf && (s.m_InstanceOf->m_Closure || s.m_InstanceOf->m_AsyncFn)) || s.m_Poisoned ||
        !program.m_NominalLayouts)
    {
        return false;
    }
    const auto k_LookupNominalLayout = [&](const std::string& name) -> const StorageLayout*
    {
        if (auto* ctx = g_ActiveBodyCtx)
        {
            if (const auto k_It = ctx->m_LayoutCache.m_Layouts.find(name); k_It != ctx->m_LayoutCache.m_Layouts.end())
            {
                return &k_It->second;
            }
        }
        const auto k_It = program.m_NominalLayouts->find(name);
        return k_It != program.m_NominalLayouts->end() ? &k_It->second : nullptr;
    };
    const auto* whole = k_LookupNominalLayout(s.m_Type.m_Name.Str());
    if (!whole)
    {
        return false;
    }
    const uint64_t k_Size = whole->m_Size;
    const auto k_NominalSize = [&](const Type& named) -> StorageLayout
    {
        if (named.m_Name == "void" && named.m_Form == Type::Form::Named)
        {
            return StorageLayout{0, 1};
        }
        const auto* it = k_LookupNominalLayout(named.m_Name.Str());
        return it ? *it : StorageLayout{0, 1};
    };
    if (Layout::HasBitfields(s))
    {
        uint64_t bits = 0;
        for (const auto& field : s.m_Fields)
        {
            const auto k_Width = Layout::BitWidth(field);
            if (k_Width != 0)
            {
                bits += k_Width;
            }
            else
            {
                bits += Layout::LayoutWith(field.m_Type, k_NominalSize).m_Size * 8;
            }
        }
        return bits == k_Size * 8;
    }
    uint64_t packed = 0;
    for (const auto& field : s.m_Fields)
    {
        packed += Layout::LayoutWith(field.m_Type, k_NominalSize).m_Size;
    }
    return k_Size == packed;
}

// Poisons the queued instances without laying them out (their group failed to
// resolve).
void DiscardPendingInstances(Program& program)
{
    for (const auto& name : ActiveUnsettledInstances(program))
    {
        if (const auto k_Found = program.m_Structures->find(name); k_Found != program.m_Structures->end())
        {
            k_Found->second->m_Poisoned = true;
        }
        else if (const auto k_E = program.m_Enumerations->find(name); k_E != program.m_Enumerations->end())
        {
            k_E->second->m_Poisoned = true;
        }
    }
    ActiveUnsettledInstances(program).clear();
    ActiveDeferredStorage(program).clear();
    if (program.m_TraitsFinal)
    {
        ActiveDeferredCopy(program).clear();
        ActiveDeferredBounds(program).clear();
    }
}

// R4c c5: the instances made in a body (traits_final) get their layout once the
// outermost one has every field resolved, through the same MeasureLayout the
// layouts pass uses (a by-value cycle is E0102, the size and depth limits
// E0002), then the storage checks of the field types resolved meanwhile run. A
// failure poisons the whole group (D201) and rethrows.
void SettlePendingInstances(Program& program)
{
    const auto k_Names = std::move(ActiveUnsettledInstances(program));
    const auto k_Checks = std::move(ActiveDeferredStorage(program));
    const auto k_Bounds = std::move(ActiveDeferredBounds(program));
    bool revisit = k_Names.size() > 1;
    ActiveUnsettledInstances(program).clear();
    ActiveDeferredStorage(program).clear();
    ActiveDeferredCopy(program).clear();
    ActiveDeferredBounds(program).clear();
    struct SettleGuard
    {
        Program& m_Program;
        const std::vector<std::string>& m_Names;
        bool m_Active = true;
        ~SettleGuard()
        {
            if (!m_Active)
            {
                return;
            }
            m_Program.m_UnsettledInstances = m_Names;
            DiscardPendingInstances(m_Program);
        }
    } guard{program, k_Names};
    std::set<std::string> active;
    CapabilityGraph graph;
    graph.SetStrictPromises(program.m_StrictCapabilityPromises);
    std::vector<Structure*> pendingStructs;
    for (const auto& name : k_Names)
    {
        const Type* type = nullptr;
        const Unit* owner = nullptr;
        Span span;
        if (const auto k_Found = program.m_Structures->find(name); k_Found != program.m_Structures->end())
        {
            type = &k_Found->second->m_Type;
            owner = k_Found->second->m_Tuple ? k_Found->second->m_GenericUnit
                                             : k_Found->second->m_InstanceOf->m_GenericUnit;
            span = k_Found->second->m_Span;
            // A legal self edge crosses indirection, so it cannot
            // affect Copy or cleanup. The presence bits feed only
            // themselves, except a struct destructor can release a
            // linear duty through an optional owner of Self.
            revisit = revisit || (type->m_Traits->m_Destructor && type->m_Traits->m_Linear);
            pendingStructs.push_back(k_Found->second);
        }
        else
        {
            auto& made = *program.m_Enumerations->at(name);
            type = &made.m_Type;
            owner = made.m_InstanceOf->m_GenericUnit;
            span = made.m_Span;
            if (revisit)
            {
                graph.Add(made);
            }
        }
        active.clear();
        MeasureLayout(program, ActiveWorkerLayouts(), active, *type, *owner->m_Source, span);
        if (HasThreadBail())
        {
            return;
        }
    }
    if (revisit)
    {
        for (Structure* s : pendingStructs)
        {
            graph.Add(*s, false, StructureHasNoPadding(program, *s));
        }
        static_cast<void>(graph.Settle());
    }
    else
    {
        for (const Structure* s : pendingStructs)
        {
            const bool k_NoPad = StructureHasNoPadding(program, *s);
            if (s->m_Tuple)
            {
                SettleFields(*s, k_NoPad, program.m_StrictCapabilityPromises);
            }
            else if (s->m_InstanceOf)
            {
                SettleInstanceTraits(*s, k_NoPad, program.m_StrictCapabilityPromises);
            }
        }
    }
    for (const auto& check : k_Bounds)
    {
        RecheckBounds(program, check);
        if (HasThreadBail())
        {
            return;
        }
    }
    for (const auto& check : k_Checks)
    {
        const UninitLinearArrayScope k_UninitScope(check.m_AllowUninit);
        ValidateArrayStorage(program, *check.m_Unit->m_Source, check.m_Type, check.m_Span);
        if (HasThreadBail())
        {
            return;
        }
    }
    guard.m_Active = false;
}

} // namespace Agni
