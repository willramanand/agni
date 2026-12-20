#include "sema/types/PromisePadding.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
#include "ir/record_layout.h"
#include "ir/type_storage.h"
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
uint64_t ProbeAppendField(StorageLayout& record, StorageLayout field)
{
    const auto align = std::max<uint64_t>(field.m_Align, 1);
    const auto offset = (record.m_Size + align - 1) / align * align;
    record.m_Size = offset + field.m_Size;
    record.m_Align = std::max(record.m_Align, align);
    return offset;
}

StorageLayout ProbeFinishRecord(StorageLayout record)
{
    record.m_Align = std::max<uint64_t>(record.m_Align, 1);
    record.m_Size = (record.m_Size + record.m_Align - 1) / record.m_Align * record.m_Align;
    return record;
}

std::optional<StorageLayout> ProbeTypeLayout(const Program& program, const Type& t,
                                             const std::vector<GenericParam>& generics,
                                             const std::vector<StorageLayout>& param_layouts,
                                             uint64_t symbolic_array_len, std::set<std::string>& active,
                                             std::string& pad_error)
{
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
    {
        size_t idx = 0;
        if (!FindTemplateParam(generics, t.m_Name.Str(), &idx) || idx >= param_layouts.size())
        {
            return std::nullopt;
        }
        return param_layouts[idx];
    }
    case Type::Form::Array:
    {
        if (t.m_Length == Type::k_Unsized || !t.m_Element)
        {
            return std::nullopt;
        }
        const auto elem =
            ProbeTypeLayout(program, *t.m_Element, generics, param_layouts, symbolic_array_len, active, pad_error);
        if (!elem)
        {
            return std::nullopt;
        }
        const uint64_t count = (t.m_Length == 0 && !t.m_LengthText.Empty()) ? symbolic_array_len : t.m_Length;
        return StorageLayout{elem->m_Size * count, elem->m_Align};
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
            const auto part =
                ProbeTypeLayout(program, elem, generics, param_layouts, symbolic_array_len, active, pad_error);
            if (!part)
            {
                return std::nullopt;
            }
            ProbeAppendField(running, *part);
            packed += part->m_Size;
        }
        const StorageLayout whole = ProbeFinishRecord(running);
        if (whole.m_Size != packed)
        {
            pad_error = "tuple field has layout padding";
            return std::nullopt;
        }
        return whole;
    }
    case Type::Form::Named:
        break;
    default:
        return std::nullopt;
    }
    if (auto bits = static_cast<uint64_t>(t.Bits()))
    {
        const auto bytes = (bits + 7) / 8;
        return StorageLayout{bytes, bytes};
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
        const auto found = program.m_NominalLayouts->find(t.m_Name.Str());
        if (found == program.m_NominalLayouts->end())
        {
            return std::nullopt;
        }
        return found->second;
    }
    if (!program.m_Structures)
    {
        return std::nullopt;
    }
    const auto sfound = program.m_Structures->find(t.m_Name.Str());
    if (sfound == program.m_Structures->end())
    {
        return std::nullopt;
    }
    const auto& inst = *sfound->second;
    if (inst.m_Tuple)
    {
        StorageLayout running;
        uint64_t packed = 0;
        for (const auto& field : inst.m_Fields)
        {
            const auto part =
                ProbeTypeLayout(program, field.m_Type, generics, param_layouts, symbolic_array_len, active, pad_error);
            if (!part)
            {
                return std::nullopt;
            }
            ProbeAppendField(running, *part);
            packed += part->m_Size;
        }
        const StorageLayout whole = ProbeFinishRecord(running);
        if (whole.m_Size != packed)
        {
            pad_error = "tuple field has layout padding";
            return std::nullopt;
        }
        return whole;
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
    std::vector<StorageLayout> child_layouts;
    child_layouts.reserve(inst.m_InstanceArgs.size());
    for (const auto& arg : inst.m_InstanceArgs)
    {
        const auto part = ProbeTypeLayout(program, arg, generics, param_layouts, symbolic_array_len, active, pad_error);
        if (!part)
        {
            active.erase(root->m_Name);
            return std::nullopt;
        }
        child_layouts.push_back(*part);
    }
    StorageLayout running;
    std::vector<StorageLayout> owns;
    owns.reserve(root->m_Fields.size());
    uint64_t packed = 0;
    for (const auto& field : root->m_Fields)
    {
        const auto part =
            ProbeTypeLayout(program, field.m_Type, root->m_Generics, child_layouts, symbolic_array_len, active, pad_error);
        if (!part)
        {
            active.erase(root->m_Name);
            return std::nullopt;
        }
        packed += part->m_Size;
        owns.push_back(layout::FieldLayout(*part, *root, field, *program.m_Target));
        ProbeAppendField(running, owns.back());
    }
    active.erase(root->m_Name);
    const bool bitfields = layout::HasBitfields(*root);
    const StorageLayout natural =
        bitfields ? layout::CStructPlaces(*root, owns, *program.m_Target).whole : ProbeFinishRecord(running);
    const StorageLayout whole = layout::Aligned(natural, layout::RecordAlignment(root->m_Annotations));
    if (bitfields)
    {
        uint64_t bits = 0;
        for (size_t i = 0; i < root->m_Fields.size(); ++i)
        {
            const auto width = layout::BitWidth(root->m_Fields[i]);
            bits += width != 0 ? width : owns[i].m_Size * 8;
        }
        if (bits != whole.m_Size * 8)
        {
            pad_error = "field struct `" + root->m_Name + "` has bitfield padding";
            return std::nullopt;
        }
    }
    else if (whole.m_Size != packed)
    {
        pad_error = "field struct `" + root->m_Name + "` has layout padding";
        return std::nullopt;
    }
    return whole;
}

std::string CheckProbePadding(const Program& program, const Structure& decl,
                              const std::vector<StorageLayout>& param_layouts, uint64_t symbolic_array_len)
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
        std::string pad_error;
        const auto base =
            ProbeTypeLayout(program, field.m_Type, decl.m_Generics, param_layouts, symbolic_array_len, active, pad_error);
        if (!base)
        {
            return pad_error.empty() ? "cannot verify layout padding for field `" + field.m_Name + "`" : pad_error;
        }
        const StorageLayout fl = layout::FieldLayout(*base, decl, field, *program.m_Target);
        owns.push_back(fl);
        offsets.push_back(ProbeAppendField(running, fl));
        packed += base->m_Size;
    }
    const bool bitfields = layout::HasBitfields(decl);
    const StorageLayout natural =
        bitfields ? layout::CStructPlaces(decl, owns, *program.m_Target).whole : ProbeFinishRecord(running);
    const StorageLayout whole = layout::Aligned(natural, layout::RecordAlignment(decl.m_Annotations));
    if (bitfields)
    {
        uint64_t bits = 0;
        for (size_t i = 0; i < decl.m_Fields.size(); ++i)
        {
            const auto width = layout::BitWidth(decl.m_Fields[i]);
            bits += width != 0 ? width : owns[i].m_Size * 8;
        }
        if (bits == whole.m_Size * 8)
        {
            return {};
        }
        return std::to_string(whole.m_Size * 8 - bits) + " padding bits (bitfield record)";
    }
    if (whole.m_Size == packed)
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
    for (const auto& [offset, index] : placed)
    {
        if (offset > end)
        {
            return "padding at offset " + std::to_string(end) + " (" + std::to_string(offset - end) +
                   " bytes before field `" + decl.m_Fields[index].m_Name + "`)";
        }
        end = std::max(end, offset + owns[index].m_Size);
    }
    return "padding at offset " + std::to_string(end) + " (" + std::to_string(whole.m_Size - end) + " trailing bytes)";
}

} // namespace
std::string GenericPlainPaddingReason(const Program& program, const Structure& decl)
{
    static constexpr StorageLayout k_Candidates[] = {
        {1, 1}, {2, 2}, {3, 1}, {4, 4}, {8, 8},
    };
    std::vector<size_t> type_indices;
    for (size_t i = 0; i < decl.m_Generics.size(); ++i)
    {
        if (!decl.m_Generics[i].m_ConstType)
        {
            type_indices.push_back(i);
        }
    }
    std::vector<StorageLayout> probe(decl.m_Generics.size(), {8, 8});
    const auto check_array_lens = [&](const std::vector<StorageLayout>& cur) -> std::string
    {
        for (const uint64_t n : {uint64_t{1}, uint64_t{3}})
        {
            if (auto msg = CheckProbePadding(program, decl, cur, n); !msg.empty())
            {
                return msg;
            }
        }
        return {};
    };
    if (type_indices.empty())
    {
        return check_array_lens(probe);
    }
    if (type_indices.size() <= 2)
    {
        std::string found;
        auto rec = [&](auto& self, size_t pos) -> bool
        {
            if (pos == type_indices.size())
            {
                found = check_array_lens(probe);
                return !found.empty();
            }
            for (const auto& cand : k_Candidates)
            {
                probe[type_indices[pos]] = cand;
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
        for (const size_t idx : type_indices)
        {
            probe[idx] = cand;
        }
        if (auto msg = check_array_lens(probe); !msg.empty())
        {
            return msg;
        }
    }
    for (const size_t pivot : type_indices)
    {
        for (const auto& pivot_cand : k_Candidates)
        {
            for (const auto& rest_cand : {StorageLayout{1, 1}, StorageLayout{8, 8}})
            {
                for (const size_t idx : type_indices)
                {
                    probe[idx] = idx == pivot ? pivot_cand : rest_cand;
                }
                if (auto msg = check_array_lens(probe); !msg.empty())
                {
                    return msg;
                }
            }
        }
    }
    return {};
}

} // namespace Agni
