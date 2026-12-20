#include "sema/types/FrameLayout.hpp"
#include "diagnostics/Recovery.hpp"
#include "sema/types/NominalLayout.hpp"
#include "sema/body/WorkerContext.hpp"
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
    program.m_NominalLayouts->erase(op.m_Type.m_Name.Str());
    program.m_NominalDepths->erase(op.m_Type.m_Name.Str());
    std::set<std::string> active;
    MeasureLayout(program, ActiveWorkerLayouts(), active, op.m_Type, source, op.m_Span);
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
            const auto* type = &field.m_Type;
            while (type->m_Form == Type::Form::Optional || type->m_Form == Type::Form::Array)
            {
                type = type->m_Element.get();
            }
            if (type->m_Form == Type::Form::Result || (type->m_Form == Type::Form::Named && type->m_Traits))
            {
                parents[type->m_Name.Str()].push_back(&parent);
            }
        }
    };
    for (const auto& [k_Name, k_S] : *program.m_Structures)
    {
        if (k_S->m_Generics.empty() && !k_S->m_Poisoned &&
            !(k_S->m_Type.m_Traits && k_S->m_Type.m_Traits->m_Parametric))
        {
            k_Index(k_S->m_Type, k_S->m_Fields);
        }
    }
    for (const auto& [k_Name, k_E] : *program.m_Enumerations)
    {
        if (k_E->m_Generics.empty() && !k_E->m_Poisoned &&
            !(k_E->m_Type.m_Traits && k_E->m_Type.m_Traits->m_Parametric))
        {
            for (const auto& variant : k_E->m_Variants)
            {
                k_Index(k_E->m_Type, variant.m_Fields);
            }
        }
    }
    std::unordered_map<const Structure*, Source*> sources;
    for (const auto& unit : program.m_Units)
    {
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (f.m_AsyncOp)
            {
                sources.emplace(f.m_AsyncOp, unit->m_Source);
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
        if (seen.insert(&frame->m_Type).second)
        {
            const auto k_Source = sources.find(frame->m_InstanceOf ? frame->m_InstanceOf : frame);
            affected.push_back({&frame->m_Type,
                                k_Source == sources.end() ? program.m_Units.front()->m_Source : k_Source->second,
                                frame->m_Span});
        }
    }
    for (size_t i = 0; i < affected.size(); ++i)
    {
        const auto k_Current = affected[i];
        program.m_NominalLayouts->erase(k_Current.m_Type->m_Name.Str());
        program.m_NominalDepths->erase(k_Current.m_Type->m_Name.Str());
        if (const auto k_It = parents.find(k_Current.m_Type->m_Name.Str()); k_It != parents.end())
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
    if (program.m_TypeFacts)
    {
        for (auto& [k_Key, facts] : *program.m_TypeFacts)
        {
            facts.m_Layout.reset();
            facts.m_StorageValid = false;
        }
    }
    std::ranges::sort(affected, {},
                      [](const Affected& a) -> std::string_view
                      {
                          return a.m_Type->m_Name.Str();
                      });
    for (const auto& [k_Type, k_Source, k_Span] : affected)
    {
        if (!program.m_NominalLayouts->contains(k_Type->m_Name.Str()))
        {
            std::set<std::string> active;
            MeasureLayout(program, ActiveWorkerLayouts(), active, *k_Type, *k_Source, k_Span);
            if (HasThreadBail())
            {
                return;
            }
        }
    }
}
} // namespace Agni
