#include "sema/types/FrameLayout.hpp"
#include "diagnostics/Recovery.hpp"
#include "sema/types/nominal_layout.h"
#include "sema/body/worker_context.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Agni
{
void MeasureAsyncFrame(Program& program, const Structure& op, Source& source)
{
    program.nominal_layouts->erase(op.type.name.str());
    program.nominal_depths->erase(op.type.name.str());
    std::set<std::string> active;
    MeasureLayout(program, ActiveWorkerLayouts(), active, op.type, source, op.span);
}
// Changing a frame invalidates every aggregate containing it by value.
// Invalidate the whole dependency closure before measuring any member so a
// parent declared first cannot see its child's provisional layout.
void RemeasureAsyncFrames(Program& program, const std::vector<const Structure*>& frames)
{
    if (frames.empty())
    {
        return;
    }
    std::unordered_map<std::string_view, std::vector<const Type*>> parents;
    const auto k_Index = [&](const Type& parent, const std::vector<Field>& fields)
    {
        for (const auto& field : fields)
        {
            const auto* type = &field.type;
            while (type->form == Type::Optional || type->form == Type::Array)
            {
                type = type->element.get();
            }
            if (type->form == Type::Result || (type->form == Type::Named && type->traits))
            {
                parents[type->name.str()].push_back(&parent);
            }
        }
    };
    for (const auto& [name, s] : *program.structures)
    {
        if (s->generics.empty() && !s->poisoned && !(s->type.traits && s->type.traits->parametric))
        {
            k_Index(s->type, s->fields);
        }
    }
    for (const auto& [name, e] : *program.enumerations)
    {
        if (e->generics.empty() && !e->poisoned && !(e->type.traits && e->type.traits->parametric))
        {
            for (const auto& variant : e->variants)
            {
                k_Index(e->type, variant.fields);
            }
        }
    }
    std::unordered_map<const Structure*, Source*> sources;
    for (const auto& unit : program.units)
    {
        for (const auto& f : unit->module.functions)
        {
            if (f.async_op)
            {
                sources.emplace(f.async_op, unit->source);
            }
        }
    }
    struct Affected
    {
        const Type* m_Type;
        Source* m_Source;
        Span m_Span;
    };
    std::vector<Affected> affected;
    std::unordered_set<const Type*> seen;
    for (const auto* frame : frames)
    {
        if (seen.insert(&frame->type).second)
        {
            const auto k_Source = sources.find(frame->instance_of ? frame->instance_of : frame);
            affected.push_back({&frame->type,
                                k_Source == sources.end() ? program.units.front()->source : k_Source->second,
                                frame->span});
        }
    }
    for (size_t i = 0; i < affected.size(); ++i)
    {
        const auto k_Current = affected[i];
        program.nominal_layouts->erase(k_Current.m_Type->name.str());
        program.nominal_depths->erase(k_Current.m_Type->name.str());
        if (const auto k_It = parents.find(k_Current.m_Type->name.str()); k_It != parents.end())
        {
            for (const auto* parent : k_It->second)
            {
                if (seen.insert(parent).second)
                {
                    affected.push_back({parent, k_Current.m_Source, k_Current.m_Span});
                }
            }
        }
    }
    // The storage memo also covers structural arrays and optionals.
    if (program.type_facts)
    {
        for (auto& [key, facts] : *program.type_facts)
        {
            facts.layout.reset();
            facts.storage_valid = false;
        }
    }
    std::ranges::sort(affected, {},
                      [](const Affected& a) -> std::string_view
                      {
                          return a.m_Type->name.str();
                      });
    for (const auto& [type, source, span] : affected)
    {
        if (!program.nominal_layouts->contains(type->name.str()))
        {
            std::set<std::string> active;
            MeasureLayout(program, ActiveWorkerLayouts(), active, *type, *source, span);
            if (HasThreadBail())
            {
                return;
            }
        }
    }
}
} // namespace Agni
