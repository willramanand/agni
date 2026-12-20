#include "sema/types/PromisePadding.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeStorage.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "target.hpp"

namespace Agni
{

namespace
{
auto ProbeAppendField(StorageLayout& record, StorageLayout field) -> uint64_t
{
    const auto k_Align = std::max<uint64_t>(field.m_Align, 1);
    const auto k_Offset = (record.m_Size + k_Align - 1) / k_Align * k_Align;
    record.m_Size = k_Offset + field.m_Size;
    record.m_Align = std::max(record.m_Align, k_Align);
    return k_Offset;
}

auto ProbeFinishRecord(StorageLayout record) -> StorageLayout
{
    record.m_Align = std::max<uint64_t>(record.m_Align, 1);
    record.m_Size = (record.m_Size + record.m_Align - 1) / record.m_Align * record.m_Align;
    return record;
}

auto ProbeTypeLayout(const Program& program, const Type& t, const std::vector<GenericParam>& generics,
                     const std::vector<StorageLayout>& paramLayouts, uint64_t symbolicArrayLen,
                     std::set<std::string>& active, std::string& padError) -> std::optional<StorageLayout>
{
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
    {
        size_t idx = 0;
        if (!FindTemplateParam(generics, t.m_Name.Str(), &idx) || idx >= paramLayouts.size())
        {
            return std::nullopt;
        }
        return paramLayouts[idx];
    }
    case Type::Form::Array:
    {
        if (t.m_Length == Type::k_Unsized || !t.m_Element)
        {
            return std::nullopt;
        }
        const auto k_Elem =
            ProbeTypeLayout(program, *t.m_Element, generics, paramLayouts, symbolicArrayLen, active, padError);
        if (!k_Elem)
        {
            return std::nullopt;
        }
        const uint64_t k_Count = (t.m_Length == 0 && !t.m_LengthText.Empty()) ? symbolicArrayLen : t.m_Length;
        return StorageLayout{k_Elem->m_Size * k_Count, k_Elem->m_Align};
    }
    case Type::Form::Tuple:
    {
        if (!t.m_Params)
        {
            return std::nullopt;
        }
        StorageLayout running;
        uint64_t packed = 0;
        for (const auto& elem : *t.m_Params)
        {
            const auto k_Part =
                ProbeTypeLayout(program, elem, generics, paramLayouts, symbolicArrayLen, active, padError);
            if (!k_Part)
            {
                return std::nullopt;
            }
            ProbeAppendField(running, *k_Part);
            packed += k_Part->m_Size;
        }
        const StorageLayout k_Whole = ProbeFinishRecord(running);
        if (k_Whole.m_Size != packed)
        {
            padError = "tuple field has layout padding";
            return std::nullopt;
        }
        return k_Whole;
    }
    case Type::Form::Named:
        break;
    case Type::Form::Optional:
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Owner:
    case Type::Form::Result:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::Interface:
    case Type::Form::FnPointer:
        return std::nullopt;
    }
    if (const auto k_Bits = static_cast<uint64_t>(t.Bits()))
    {
        const auto k_Bytes = (k_Bits + 7) / 8;
        return StorageLayout{k_Bytes, k_Bytes};
    }
    if (t.Simd())
    {
        return SimdLayout(t);
    }
    if (!t.m_Traits || !t.m_Traits->m_Parametric)
    {
        if (!program.m_NominalLayouts)
        {
            return std::nullopt;
        }
        const auto k_Found = program.m_NominalLayouts->find(t.m_Name.Str());
        if (k_Found == program.m_NominalLayouts->end())
        {
            return std::nullopt;
        }
        return k_Found->second;
    }
    if (!program.m_Structures)
    {
        return std::nullopt;
    }
    const auto k_Sfound = program.m_Structures->find(t.m_Name.Str());
    if (k_Sfound == program.m_Structures->end())
    {
        return std::nullopt;
    }
    const auto& inst = *k_Sfound->second;
    if (inst.m_Tuple)
    {
        StorageLayout running;
        uint64_t packed = 0;
        for (const auto& field : inst.m_Fields)
        {
            const auto k_Part =
                ProbeTypeLayout(program, field.m_Type, generics, paramLayouts, symbolicArrayLen, active, padError);
            if (!k_Part)
            {
                return std::nullopt;
            }
            ProbeAppendField(running, *k_Part);
            packed += k_Part->m_Size;
        }
        const StorageLayout k_Whole = ProbeFinishRecord(running);
        if (k_Whole.m_Size != packed)
        {
            padError = "tuple field has layout padding";
            return std::nullopt;
        }
        return k_Whole;
    }
    if (!inst.m_InstanceOf)
    {
        return std::nullopt;
    }
    const auto* root = inst.m_InstanceOf;
    if (!active.insert(root->m_Name).second)
    {
        return std::nullopt;
    }
    std::vector<StorageLayout> childLayouts;
    childLayouts.reserve(inst.m_InstanceArgs.size());
    for (const auto& arg : inst.m_InstanceArgs)
    {
        const auto k_Part = ProbeTypeLayout(program, arg, generics, paramLayouts, symbolicArrayLen, active, padError);
        if (!k_Part)
        {
            active.erase(root->m_Name);
            return std::nullopt;
        }
        childLayouts.push_back(*k_Part);
    }
    StorageLayout running;
    std::vector<StorageLayout> owns;
    owns.reserve(root->m_Fields.size());
    uint64_t packed = 0;
    for (const auto& field : root->m_Fields)
    {
        const auto k_Part =
            ProbeTypeLayout(program, field.m_Type, root->m_Generics, childLayouts, symbolicArrayLen, active, padError);
        if (!k_Part)
        {
            active.erase(root->m_Name);
            return std::nullopt;
        }
        packed += k_Part->m_Size;
        owns.push_back(Layout::FieldLayout(*k_Part, *root, field, *program.m_Target));
        ProbeAppendField(running, owns.back());
    }
    active.erase(root->m_Name);
    const bool k_Bitfields = Layout::HasBitfields(*root);
    const StorageLayout k_Natural =
        k_Bitfields ? Layout::CStructPlaces(*root, owns, *program.m_Target).m_Whole : ProbeFinishRecord(running);
    const StorageLayout k_Whole = Layout::Aligned(k_Natural, Layout::RecordAlignment(root->m_Annotations));
    if (k_Bitfields)
    {
        uint64_t bits = 0;
        for (size_t i = 0; i < root->m_Fields.size(); ++i)
        {
            const auto k_Width = Layout::BitWidth(root->m_Fields[i]);
            bits += k_Width != 0 ? k_Width : owns[i].m_Size * 8;
        }
        if (bits != k_Whole.m_Size * 8)
        {
            padError = "field struct `" + root->m_Name + "` has bitfield padding";
            return std::nullopt;
        }
    }
    else if (k_Whole.m_Size != packed)
    {
        padError = "field struct `" + root->m_Name + "` has layout padding";
        return std::nullopt;
    }
    return k_Whole;
}

auto CheckProbePadding(const Program& program, const Structure& decl, const std::vector<StorageLayout>& paramLayouts,
                       uint64_t symbolicArrayLen) -> std::string
{
    std::vector<StorageLayout> owns;
    std::vector<uint64_t> offsets;
    owns.reserve(decl.m_Fields.size());
    offsets.reserve(decl.m_Fields.size());
    StorageLayout running;
    uint64_t packed = 0;
    std::set<std::string> active;
    active.insert(decl.m_Name);
    for (const auto& field : decl.m_Fields)
    {
        std::string padError;
        const auto k_Base =
            ProbeTypeLayout(program, field.m_Type, decl.m_Generics, paramLayouts, symbolicArrayLen, active, padError);
        if (!k_Base)
        {
            return padError.empty() ? "cannot verify layout padding for field `" + field.m_Name + "`" : padError;
        }
        const StorageLayout k_Fl = Layout::FieldLayout(*k_Base, decl, field, *program.m_Target);
        owns.push_back(k_Fl);
        offsets.push_back(ProbeAppendField(running, k_Fl));
        packed += k_Base->m_Size;
    }
    const bool k_Bitfields = Layout::HasBitfields(decl);
    const StorageLayout k_Natural =
        k_Bitfields ? Layout::CStructPlaces(decl, owns, *program.m_Target).m_Whole : ProbeFinishRecord(running);
    const StorageLayout k_Whole = Layout::Aligned(k_Natural, Layout::RecordAlignment(decl.m_Annotations));
    if (k_Bitfields)
    {
        uint64_t bits = 0;
        for (size_t i = 0; i < decl.m_Fields.size(); ++i)
        {
            const auto k_Width = Layout::BitWidth(decl.m_Fields[i]);
            bits += k_Width != 0 ? k_Width : owns[i].m_Size * 8;
        }
        if (bits == k_Whole.m_Size * 8)
        {
            return {};
        }
        return std::to_string(k_Whole.m_Size * 8 - bits) + " padding bits (bitfield record)";
    }
    if (k_Whole.m_Size == packed)
    {
        return {};
    }
    std::vector<std::pair<uint64_t, size_t>> placed;
    placed.reserve(decl.m_Fields.size());
    for (size_t i = 0; i < decl.m_Fields.size(); ++i)
    {
        placed.emplace_back(offsets[i], i);
    }
    std::sort(placed.begin(), placed.end());
    uint64_t end = 0;
    for (const auto& [k_Offset, k_Index] : placed)
    {
        if (k_Offset > end)
        {
            return "padding at offset " + std::to_string(end) + " (" + std::to_string(k_Offset - end) +
                   " bytes before field `" + decl.m_Fields[k_Index].m_Name + "`)";
        }
        end = std::max(end, k_Offset + owns[k_Index].m_Size);
    }
    return "padding at offset " + std::to_string(end) + " (" + std::to_string(k_Whole.m_Size - end) +
           " trailing bytes)";
}

} // namespace
auto GenericPlainPaddingReason(const Program& program, const Structure& decl) -> std::string
{
    static constexpr StorageLayout k_Candidates[] = {
        {1, 1}, {2, 2}, {3, 1}, {4, 4}, {8, 8},
    };
    std::vector<size_t> typeIndices;
    for (size_t i = 0; i < decl.m_Generics.size(); ++i)
    {
        if (!decl.m_Generics[i].m_ConstType)
        {
            typeIndices.push_back(i);
        }
    }
    std::vector<StorageLayout> probe(decl.m_Generics.size(), {8, 8});
    const auto k_CheckArrayLens = [&](const std::vector<StorageLayout>& cur) -> std::string
    {
        for (const uint64_t k_N : {uint64_t{1}, uint64_t{3}})
        {
            if (auto msg = CheckProbePadding(program, decl, cur, k_N); !msg.empty())
            {
                return msg;
            }
        }
        return {};
    };
    if (typeIndices.empty())
    {
        return k_CheckArrayLens(probe);
    }
    if (typeIndices.size() <= 2)
    {
        std::string found;
        auto rec = [&](auto& self, size_t pos) -> bool
        {
            if (pos == typeIndices.size())
            {
                found = k_CheckArrayLens(probe);
                return !found.empty();
            }
            for (const auto& cand : k_Candidates)
            {
                probe[typeIndices[pos]] = cand;
                if (self(self, pos + 1))
                {
                    return true;
                }
            }
            return false;
        };
        rec(rec, 0);
        return found;
    }
    for (const auto& cand : k_Candidates)
    {
        for (const size_t k_Idx : typeIndices)
        {
            probe[k_Idx] = cand;
        }
        if (auto msg = k_CheckArrayLens(probe); !msg.empty())
        {
            return msg;
        }
    }
    for (const size_t k_Pivot : typeIndices)
    {
        for (const auto& pivotCand : k_Candidates)
        {
            for (const auto& restCand : {StorageLayout{1, 1}, StorageLayout{8, 8}})
            {
                for (const size_t k_Idx : typeIndices)
                {
                    probe[k_Idx] = k_Idx == k_Pivot ? pivotCand : restCand;
                }
                if (auto msg = k_CheckArrayLens(probe); !msg.empty())
                {
                    return msg;
                }
            }
        }
    }
    return {};
}

} // namespace Agni
