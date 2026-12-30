#include "sema/types/NominalLayout.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "base/DepthLimits.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeStorage.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto AggregateMessage(size_t limit) -> std::string
{
    return "aggregate nesting exceeds the compiler's stack-derived limit of " + std::to_string(limit) + " levels";
}
} // namespace

auto MeasureLayout(Program& program, WorkerLayouts* worker, std::set<std::string>& active, const Type& type,
                   Source& source, Span span) -> MeasuredLayout
{
    const size_t k_AggregateLimit = GetDepthLimits().m_Aggregate;
    const auto k_Check = [&](const MeasuredLayout& measured)
    {
        if (HasThreadBail())
        {
            return measured;
        }
        if (measured.first.m_Size > k_StorageLimit)
        {
            RecordThreadStop(source, "E0002", "aggregate layout exceeds 1 MiB", span);
            return measured;
        }
        if (measured.second > k_AggregateLimit)
        {
            RecordThreadStop(source, "E0002", AggregateMessage(k_AggregateLimit), span);
            return measured;
        }
        return measured;
    };
    if (type.m_Form == Type::Form::Optional && !type.NullNiche())
    { // H4.2c: a niche `T*?` is a word
        auto [inner, depth] = MeasureLayout(program, worker, active, *type.m_Element, source, span);
        if (HasThreadBail())
        {
            return {};
        }
        StorageLayout out{1, 1};
        Layout::AppendField(out, inner);
        return k_Check({Layout::FinishRecord(out), depth + 1});
    }
    if (type.Bits() || type.m_Form == Type::Form::Owner || type.Reference() || type.Pointer() || type.FnPointer() ||
        type.NullNiche() || type.m_Form == Type::Form::Parameter || type.Simd())
    {
        return {Layout::LayoutWith(type,
                                   [](const Type&)
                                   {
                                       return StorageLayout{};
                                   }),
                0};
    }
    if (type.m_Form == Type::Form::Array)
    {
        auto [inner, depth] = MeasureLayout(program, worker, active, *type.m_Element, source, span);
        if (HasThreadBail())
        {
            return {};
        }
        const auto k_Size = inner.m_Size != 0 && type.m_Length > Layout::k_SaturatedSize / inner.m_Size
                                ? Layout::k_SaturatedSize
                                : inner.m_Size * type.m_Length;
        return k_Check({{k_Size, inner.m_Align}, depth + 1});
    }
    if (type.m_Form == Type::Form::Named && (type.m_Name == "void" || type.m_Name.Empty()))
    {
        // R9 step 4 / L7.3: void generic payloads and uninferred closure
        // placeholders hold nothing.
        return {StorageLayout{0, 1}, 0};
    }
    // A by-value use of a type that failed poisons the containing layout (D201).
    if (IsPoisonedNominal(program, type))
    {
        RecordThreadPoisoned();
        return {};
    }
    if (active.contains(type.m_Name))
    {
        RecordThreadStop(source, "E0102", "recursive by-value struct layout involving " + type.m_Name, span);
        return {};
    }
    if (const auto k_Found = program.m_NominalLayouts->find(type.m_Name); k_Found != program.m_NominalLayouts->end())
    {
        return {k_Found->second, program.m_NominalDepths->at(type.m_Name)};
    }
    if (worker)
    {
        if (const auto k_Found = worker->m_Layouts.find(type.m_Name); k_Found != worker->m_Layouts.end())
        {
            return {k_Found->second, worker->m_Depths.at(type.m_Name)};
        }
    }
    if (active.size() >= k_AggregateLimit)
    {
        RecordThreadStop(source, "E0002", AggregateMessage(k_AggregateLimit), span);
        return {};
    }
    active.insert(type.m_Name);
    size_t depth = 1;
    const auto k_Record = [&](const std::vector<Field>& fields, const Structure* owner)
    {
        StorageLayout out;
        std::vector<StorageLayout> own;
        own.reserve(fields.size());
        for (const auto& field : fields)
        {
            auto [inner, fieldDepth] = k_Check(MeasureLayout(program, worker, active, field.m_Type, source, span));
            if (HasThreadBail())
            {
                return StorageLayout{};
            }
            // H3.1b2: a field `@layout::align(N)` raises the field's alignment, not
            // its size; H3.2a / H3.2b: a packed record caps it (clang pack rule per
            // target, L13).
            own.push_back(owner ? Layout::FieldLayout(inner, *owner, field, *program.m_Target)
                                : Layout::FieldAligned(inner, Layout::RecordAlignment(field.m_Annotations)));
            Layout::AppendField(out, own.back());
            depth = std::max(depth, fieldDepth + 1);
            k_Check({out, depth});
            if (HasThreadBail())
            {
                return StorageLayout{};
            }
        }
        // H3.3a: bitfields share units by the target's C rule
        // (src/ir/record_layout.cc).
        if (owner && Layout::HasBitfields(*owner))
        {
            return Layout::CStructPlaces(*owner, own, *program.m_Target).m_Whole;
        }
        return Layout::FinishRecord(out);
    };
    StorageLayout result;
    if (type.m_Traits && type.m_Traits->m_Enumeration)
    {
        const auto& en = *program.m_Enumerations->at(type.m_Name);
        if (en.m_ReprType)
        {
            auto [inner, reprDepth] = k_Check(MeasureLayout(program, worker, active, *en.m_ReprType, source, span));
            if (HasThreadBail())
            {
                return {};
            }
            result = inner;
            depth = std::max(depth, reprDepth);
        }
        else
        {
            std::vector<StorageLayout> variantLayouts;
            variantLayouts.reserve(en.m_Variants.size());
            for (const auto& variant : en.m_Variants)
            {
                variantLayouts.push_back(k_Record(variant.m_Fields, nullptr));
                if (HasThreadBail())
                {
                    return {};
                }
            }
            const auto k_Payload = Layout::UnionOf(variantLayouts);
            result = {4, 4};
            if (k_Payload.m_Size > 0 || k_Payload.m_Align > 1)
            {
                Layout::AppendField(result, k_Payload);
            }
            result = Layout::FinishRecord(result);
            k_Check({result, depth});
            if (HasThreadBail())
            {
                return {};
            }
        }
    }
    else
    {
        const auto& structure = *program.m_Structures->at(type.m_Name);
        StorageLayout natural;
        if (structure.m_CUnion)
        {
            // H3.1b3: every member at offset 0 (src/ir/record_layout.cc UnionOf).
            std::vector<StorageLayout> members;
            members.reserve(structure.m_Fields.size());
            for (const auto& field : structure.m_Fields)
            {
                auto [inner, fieldDepth] = k_Check(MeasureLayout(program, worker, active, field.m_Type, source, span));
                if (HasThreadBail())
                {
                    return {};
                }
                members.push_back(Layout::FieldAligned(inner, Layout::RecordAlignment(field.m_Annotations)));
                depth = std::max(depth, fieldDepth + 1);
            }
            natural = Layout::UnionOf(members);
        }
        else
        {
            natural = k_Record(structure.m_Fields, &structure);
            if (HasThreadBail())
            {
                return {};
            }
        }
        // H3.1b: `@layout::align(N)` raises the record (one engine rule,
        // src/ir/record_layout.cc).
        result = Layout::Aligned(natural, Layout::RecordAlignment(structure.m_Annotations));
    }
    k_Check({result, depth});
    if (HasThreadBail())
    {
        return {};
    }
    active.erase(type.m_Name);
    if (worker)
    {
        worker->m_Layouts[type.m_Name] = result;
        worker->m_Depths[type.m_Name] = depth;
    }
    else
    {
        (*program.m_NominalLayouts)[type.m_Name] = result;
        (*program.m_NominalDepths)[type.m_Name] = depth;
    }
    return {result, depth};
}

} // namespace Agni
